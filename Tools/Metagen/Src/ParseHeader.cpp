// Tools/Metagen/Src/ParseHeader.cpp
// Parses the META_STRUCT / META_ENUM / META_PROPERTY macro tags and the comment tags in C++ headers.
//
// Tags:
//   - The comment form is //[[meta::struct|enum|property[.Name = value]]].
//   - The tag stands on its own line ABOVE the declaration.
//
// Limits:
//   - Only the tagged declarations are understood.
//   - Everything else is walked over with brace tracking so namespaces are known.
//   - Anything the parser cannot represent exactly is an error with a line number.
#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "Lexer.h"
#include "Metagen.h"
#include "ProfileZone.h"

namespace metagen
{
	namespace
	{
		constexpr std::string_view TAG_STRUCT = "META_STRUCT";
		constexpr std::string_view TAG_ENUM = "META_ENUM";
		constexpr std::string_view TAG_PROPERTY = "META_PROPERTY";
		constexpr std::string_view TAG_PREFIX = "META_";

		// Thread-safety annotations that may stand behind the name of a data member (Source/Core/ThreadSafety.h and the names
		// Clang's documentation uses). A fixed list: with any other macro, `f32 m_A MACRO(b);` reads like the function
		// `API f32 Length(int count);`.
		constexpr std::string_view MEMBER_ANNOTATION_MACROS[] =
		{
			"CORE_GUARDED_BY",
			"GUARDED_BY",
			"PT_GUARDED_BY",
		};

		bool IsWordToken(const Token& token)
		{
			return token.m_Type == TokenType::IDENTIFIER || token.m_Type == TokenType::NUMBER;
		}

		// True for '(' '[' '{'.
		bool IsOpeningBracket(const Token& token)
		{
			const bool isParenthesis = token.Is('(');
			const bool isSquare = token.Is('[');
			const bool isCurly = token.Is('{');

			return isParenthesis || isSquare || isCurly;
		}

		// True for ')' ']' '}'.
		bool IsClosingBracket(const Token& token)
		{
			const bool isParenthesis = token.Is(')');
			const bool isSquare = token.Is(']');
			const bool isCurly = token.Is('}');

			return isParenthesis || isSquare || isCurly;
		}

		// True for `public`, `private` and `protected`.
		bool IsAccessSpecifier(const Token& token)
		{
			const bool isPublic = token.Is("public");
			const bool isPrivate = token.Is("private");
			const bool isProtected = token.Is("protected");

			return isPublic || isPrivate || isProtected;
		}

		// True for `union`, `struct` and `class`.
		bool IsRecordKeyword(const Token& token)
		{
			const bool isUnion = token.Is("union");
			const bool isStruct = token.Is("struct");
			const bool isClass = token.Is("class");

			return isUnion || isStruct || isClass;
		}

		// True for `struct`, `class`, `union` and `enum`: the words that start a nested type.
		bool IsTypeDefinitionKeyword(const Token& token)
		{
			const bool isRecord = IsRecordKeyword(token);
			const bool isEnum = token.Is("enum");

			return isRecord || isEnum;
		}

		// True for `mutable`, `const` and `volatile`.
		bool IsMemberQualifierKeyword(const Token& token)
		{
			const bool isMutable = token.Is("mutable");
			const bool isConst = token.Is("const");
			const bool isVolatile = token.Is("volatile");

			return isMutable || isConst || isVolatile;
		}

		// True for `decltype` and `alignas`: words that are followed by '(' without being a macro call.
		bool IsDecltypeOrAlignas(const Token& token)
		{
			const bool isDecltype = token.Is("decltype");
			const bool isAlignas = token.Is("alignas");

			return isDecltype || isAlignas;
		}

		// True when the token after `index` lies below `end` and is '('.
		bool IsCallStart(const std::vector<Token>& tokens, size_t index, size_t end)
		{
			const size_t next = index + 1;

			if (next >= end)
			{
				return false;
			}

			return tokens[next].Is('(');
		}

		bool IsMemberAnnotation(const Token& token)
		{
			for (const std::string_view macro : MEMBER_ANNOTATION_MACROS)
			{
				if (token.Is(macro))
				{
					return true;
				}
			}

			return false;
		}

		// The index behind the annotation call that starts at `index`; `index` itself when none does, or when it has no end.
		size_t SkipMemberAnnotation(const std::vector<Token>& tokens, size_t index)
		{
			if (!IsMemberAnnotation(tokens[index]))
			{
				return index;
			}

			if (!IsCallStart(tokens, index, tokens.size()))
			{
				return index;
			}

			size_t depth = 0;

			for (size_t k = index + 1; k < tokens.size(); ++k)
			{
				if (tokens[k].Is('('))
				{
					++depth;
				}
				else if (tokens[k].Is(')'))
				{
					--depth;
				}

				if (depth == 0)
				{
					return k + 1;
				}
			}

			return index;
		}

		// Takes the calls of the annotation macros out of the tokens: they say nothing about the member they stand behind.
		void RemoveMemberAnnotations(std::vector<Token>& tokens)
		{
			// Most headers hold no annotation: nothing moves before the first one.
			const auto firstAnnotation = std::find_if(tokens.begin(), tokens.end(), IsMemberAnnotation);
			size_t index = static_cast<size_t>(firstAnnotation - tokens.begin());
			size_t kept = index;

			while (index < tokens.size())
			{
				const size_t behindAnnotation = SkipMemberAnnotation(tokens, index);

				if (behindAnnotation != index)
				{
					index = behindAnnotation;
					continue;
				}

				tokens[kept] = tokens[index];
				++kept;
				++index;
			}

			tokens.resize(kept);
		}

		// True for an identifier that starts with `META_`: a declaration tag macro.
		bool IsTagMacroToken(const Token& token)
		{
			if (token.m_Type != TokenType::IDENTIFIER)
			{
				return false;
			}

			return token.m_Text.substr(0, TAG_PREFIX.size()) == TAG_PREFIX;
		}

		// Joins tokens into normalised source text: no spaces except between two words and after commas.
		std::string JoinTokens(const Token* begin, const Token* end)
		{
			std::string out;

			for (const Token* token = begin; token != end; ++token)
			{
				const bool isFirst = token == begin;
				const Token& previous = isFirst ? *token : token[-1];
				const bool isWord = IsWordToken(*token);
				const bool isPreviousWord = IsWordToken(previous);

				if (!isFirst && isWord && isPreviousWord)
				{
					out.push_back(' ');
				}

				out.append(token->m_Text);

				const bool isComma = token->Is(',');
				const bool isLastToken = token + 1 == end;

				if (isComma && !isLastToken)
				{
					out.push_back(' ');
				}
			}

			return out;
		}

		// One parsed `//[[meta::property[.Serialize = true, .DebugName = "x"]]]` comment tag.
		struct CommentTag
		{
			std::string m_Name; // "struct", "enum" or "property"
			// the struct in namespace meta that type-checks the designators: "Struct", "Enum", "Property"
			std::string m_Type;
			std::vector<Attribute> m_Designators; // key without the dot, value as written
		};

		std::string_view TrimSpaces(std::string_view text)
		{
			while (true)
			{
				const bool isEmpty = text.empty();

				if (isEmpty)
				{
					break;
				}

				const char first = text.front();

				if (first != ' ' && first != '\t')
				{
					break;
				}

				text.remove_prefix(1);
			}

			while (true)
			{
				const bool isEmpty = text.empty();

				if (isEmpty)
				{
					break;
				}

				const char last = text.back();

				if (last != ' ' && last != '\t')
				{
					break;
				}

				text.remove_suffix(1);
			}

			return text;
		}

		bool IsWordCharacter(char c)
		{
			return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
		}

		// The index of the first character at or after `index` that is not a word character (or the text's size).
		size_t SkipWordCharacters(std::string_view text, size_t index)
		{
			while (true)
			{
				const bool isAtEnd = index >= text.size();

				if (isAtEnd)
				{
					return index;
				}

				const char character = text[index];
				const bool isWordCharacter = IsWordCharacter(character);

				if (!isWordCharacter)
				{
					return index;
				}

				++index;
			}
		}

		// Splits `a = 1, b = "x,y", c = f(1, 2)` at the commas outside strings and brackets.
		std::vector<std::string_view> SplitTopLevelCommas(std::string_view body)
		{
			std::vector<std::string_view> items;
			size_t itemBegin = 0;
			int depth = 0;
			char quote = 0;

			for (size_t i = 0; i < body.size(); ++i)
			{
				const char c = body[i];

				if (quote)
				{
					if (c == '\\')
					{
						++i;
					}
					else if (c == quote)
					{
						quote = 0;
					}
				}
				else if (c == '"' || c == '\'')
				{
					quote = c;
				}
				else if (c == '(' || c == '[' || c == '{')
				{
					++depth;
				}
				else if (c == ')' || c == ']' || c == '}')
				{
					--depth;
				}
				else if (c == ',' && depth == 0)
				{
					items.push_back(body.substr(itemBegin, i - itemBegin));
					itemBegin = i + 1;
				}
			}

			items.push_back(body.substr(itemBegin));

			return items;
		}

		// True for a designator metagen acts on whose value is neither `true` nor `false`. `.Skip = 1` is valid C++, so the
		// compiler would accept the tag, while metagen would leave the switch off.
		bool IsSwitchWithoutBool(const Attribute& designator)
		{
			constexpr std::string_view SWITCHES[] = { "Hlsl", "HlslStructured", "Skip", "Transient" };
			const bool isSwitch = std::ranges::find(SWITCHES, designator.m_Key) != std::end(SWITCHES);

			return isSwitch && designator.m_Value != "true" && designator.m_Value != "false";
		}

		// Returns an empty string on success, else the error text. `text` is what stands between `//[[` and `]]`.
		// Not ours (does not start with `meta::`): isOurs = false, no error: other tools may use //[[...]] comments.
		std::string ParseCommentTag(std::string_view text, bool& isOurs, CommentTag& out)
		{
			constexpr std::string_view NAMESPACE_PREFIX = "meta::";
			text = TrimSpaces(text);
			isOurs = text.substr(0, NAMESPACE_PREFIX.size()) == NAMESPACE_PREFIX;

			if (!isOurs)
			{
				return {};
			}

			text.remove_prefix(NAMESPACE_PREFIX.size());
			const size_t nameEnd = SkipWordCharacters(text, 0);

			out.m_Name = std::string(text.substr(0, nameEnd));

			if (out.m_Name == "struct")
			{
				out.m_Type = "Struct";
			}
			else if (out.m_Name == "enum")
			{
				out.m_Type = "Enum";
			}
			else if (out.m_Name == "property")
			{
				out.m_Type = "Property";
			}
			else
			{
				return "unknown tag meta::" + out.m_Name + " (known: meta::struct, meta::enum, meta::property)";
			}

			text = TrimSpaces(text.substr(nameEnd));

			if (text.empty())
			{
				return {};
			}

			const char firstCharacter = text.front();
			const char lastCharacter = text.back();

			if (firstCharacter != '[' || lastCharacter != ']')
			{
				return "expected meta::" + out.m_Name + "[.Designator = value, ...] or just meta::" + out.m_Name;
			}

			const std::string_view body = TrimSpaces(text.substr(1, text.size() - 2));

			if (body.empty())
			{
				return {};
			}

			for (std::string_view item : SplitTopLevelCommas(body))
			{
				item = TrimSpaces(item);

				const bool isItemEmpty = item.empty();
				const char itemFirst = isItemEmpty ? '\0' : item.front();

				if (isItemEmpty || itemFirst != '.')
				{
					return "meta::" + out.m_Name + " items are designators like .Name = value, found '" + std::string(item) +
						"'";
				}

				const size_t keyEnd = SkipWordCharacters(item, 1);
				const std::string_view rest = TrimSpaces(item.substr(keyEnd));
				const bool isRestEmpty = rest.empty();
				const char restFirst = isRestEmpty ? '\0' : rest.front();
				const std::string_view valueText = isRestEmpty ? rest : TrimSpaces(rest.substr(1));
				const bool isValueEmpty = valueText.empty();

				if (keyEnd == 1 || isRestEmpty || restFirst != '=' || isValueEmpty)
				{
					return "designator '" + std::string(item) + "' needs a name and a value: .Name = value";
				}

				Attribute designator;
				designator.m_Key = std::string(item.substr(1, keyEnd - 1));
				designator.m_Value = std::string(valueText);

				if (IsSwitchWithoutBool(designator))
				{
					return "designator '" + std::string(item) + "' takes true or false";
				}

				out.m_Designators.push_back(std::move(designator));
			}

			return {};
		}

		// True for a //[[...]] comment of another tool, which metagen ignores wherever it stands.
		bool IsForeignCommentTag(const Token& token)
		{
			if (token.m_Type != TokenType::COMMENT_TAG)
			{
				return false;
			}

			CommentTag parsed;
			bool isOurs = false;
			ParseCommentTag(token.m_Text, isOurs, parsed);

			return !isOurs;
		}

		// A comment tag's designators as the attributes the rest of metagen understands. `Skip` / `Transient` are the flags
		// `skip` / `transient` (only when true); `Type = "Vec4"` is `type = Vec4`; every other designator keeps its name.
		std::vector<Attribute> DesignatorsToAttributes(const std::vector<Attribute>& designators)
		{
			std::vector<Attribute> attributes;

			for (const Attribute& designator : designators)
			{
				if (designator.m_Key == "Skip" || designator.m_Key == "Transient")
				{
					if (designator.m_Value == "true")
					{
						Attribute flag;
						flag.m_Key = designator.m_Key == "Skip" ? "skip" : "transient";
						attributes.push_back(std::move(flag));
					}

					continue;
				}

				Attribute attribute = designator;
				const std::string& value = designator.m_Value;

				const bool isTypeKey = designator.m_Key == "Type";
				const bool isLongEnough = value.size() >= 2;
				const char firstCharacter = isLongEnough ? value.front() : '\0';
				const char lastCharacter = isLongEnough ? value.back() : '\0';

				if (isTypeKey && firstCharacter == '"' && lastCharacter == '"')
				{
					attribute.m_Key = "type";
					attribute.m_Value = value.substr(1, value.size() - 2);
				}

				attributes.push_back(std::move(attribute));
			}

			return attributes;
		}

		// HLSL scalar and vector types of a constant buffer and the C++ spellings that mean them (last name component only).
		struct HLSLType
		{
			const char* m_CppName;
			const char* m_HlslName;
			uint32_t m_Size;
		};

		constexpr HLSLType HLSL_TYPES[] =
		{
			{ "f32", "float", 4 },
			{ "float", "float", 4 },
			{ "i32", "int", 4 },
			{ "int", "int", 4 },
			{ "u32", "uint", 4 },
			{ "unsigned", "uint", 4 },
			{ "Vec2", "float2", 8 },
			{ "float2", "float2", 8 },
			{ "Vec3", "float3", 12 },
			{ "float3", "float3", 12 },
			{ "Vec4", "float4", 16 },
			{ "float4", "float4", 16 },
			{ "Mat4", "float4x4", 64 },
			{ "float4x4", "float4x4", 64 },
		};
		constexpr uint32_t HLSL_ROW_SIZE = 16; // constant buffer rows: a member never straddles one

		std::string Unquote(const std::string& text)
		{
			const bool isLongEnough = text.size() >= 2;
			const char firstCharacter = isLongEnough ? text.front() : '\0';
			const char lastCharacter = isLongEnough ? text.back() : '\0';

			if (firstCharacter == '"' && lastCharacter == '"')
			{
				return text.substr(1, text.size() - 2);
			}

			return text;
		}

		struct Scope
		{
			bool m_IsNamespace = false;
			bool m_IsAnonymous = false;
			std::string m_Name;
		};

		// bytes of f32 / i32 / u32: the element of an HLSL vector built from a C array
		constexpr uint32_t HLSL_SCALAR_SIZE = 4;

		// Rounds a byte size up to whole constant buffer rows.
		constexpr uint32_t RoundUpToHLSLRow(uint32_t size)
		{
			return (size + HLSL_ROW_SIZE - 1) / HLSL_ROW_SIZE * HLSL_ROW_SIZE;
		}

		// The HLSL type for a C++ member type spelling (last `::` component only), or nullptr when there is none.
		const HLSLType* FindHLSLType(std::string_view cppType)
		{
			const size_t separator = cppType.rfind("::");

			if (separator != std::string_view::npos)
			{
				cppType.remove_prefix(separator + 2);
			}

			for (const HLSLType& candidate : HLSL_TYPES)
			{
				if (cppType == candidate.m_CppName)
				{
					return &candidate;
				}
			}

			return nullptr;
		}

		// A C array of 2 to 4 scalars (`f32 m_Row0[4]`) is the HLSL vector of that width: the bytes are the same. 0 otherwise.
		uint32_t HLSLArrayVectorWidth(const FieldDeclaration& field)
		{
			const bool isArray = field.m_ContainerType == ContainerType::ARRAY;
			const bool isSingleDigit = field.m_CountExpression.size() == 1;
			const char countCharacter = isSingleDigit ? field.m_CountExpression[0] : '\0';

			if (isArray && countCharacter >= '2' && countCharacter <= '4')
			{
				return static_cast<uint32_t>(countCharacter - '0');
			}

			return 0;
		}

		// Declarations that start with one of these words are not data members.
		constexpr const char* NON_DATA_MEMBER_KEYWORDS[] =
		{
			"static",
			"using",
			"typedef",
			"friend",
			"static_assert",
			"template",
			"constexpr",
			"inline",
			"consteval",
			"virtual",
			"explicit",
			"operator",
		};

		// Words that may follow the parameter list of a function; after `Name(args)` they keep it a function declaration.
		constexpr const char* FUNCTION_QUALIFIER_KEYWORDS[] =
		{
			"const",
			"noexcept",
			"override",
			"final",
			"volatile",
			"mutable",
			"requires",
			"throw",
			"try",
			"constexpr",
			"consteval",
		};

		bool IsFunctionQualifier(const Token& token)
		{
			for (const char* word : FUNCTION_QUALIFIER_KEYWORDS)
			{
				if (token.Is(word))
				{
					return true;
				}
			}

			return false;
		}

		// Tokens `std :: vector <` / `std :: array <` come before the template arguments.
		constexpr size_t STD_CONTAINER_ARGUMENTS_OFFSET = 4;
		// Shortest token run that can be `std::name<X>`.
		constexpr size_t STD_CONTAINER_MIN_TOKENS = 5;

		// True when [typeBegin, typeEnd) is `std::<name><...>`.
		bool IsStdContainer(const Token* typeBegin, const Token* typeEnd, const char* name)
		{
			const size_t typeLength = static_cast<size_t>(typeEnd - typeBegin);

			if (typeLength < STD_CONTAINER_MIN_TOKENS)
			{
				return false;
			}

			const bool isStd = typeBegin[0].Is("std");
			const bool isScope = typeBegin[1].Is("::");
			const bool isName = typeBegin[2].Is(name);
			const bool isOpenAngle = typeBegin[3].Is('<');
			const bool isCloseAngle = typeEnd[-1].Is('>');

			return isStd && isScope && isName && isOpenAngle && isCloseAngle;
		}

		// The first '=' token in [begin, end), or nullptr.
		const Token* FindEqualsToken(const Token* begin, const Token* end)
		{
			for (const Token* token = begin; token != end; ++token)
			{
				if (token->Is('='))
				{
					return token;
				}
			}

			return nullptr;
		}

		// After the `operator` keyword at `index`: skips the operator name (`==`, `()`, `<`), which must not count as an
		// initializer or template bracket, and returns the index of the parameter list's '(' (or `close`).
		size_t SkipOperatorName(const std::vector<Token>& tokens, size_t index, size_t close)
		{
			++index;

			const bool isOpenParenthesis = tokens[index].Is('(');

			if (isOpenParenthesis)
			{
				const bool isEmptyParentheses = tokens[index + 1].Is(')');

				if (isEmptyParentheses)
				{
					index += 2;
				}
			}

			while (true)
			{
				const bool isAtClose = index >= close;

				if (isAtClose)
				{
					break;
				}

				const bool isOpenParameterList = tokens[index].Is('(');

				if (isOpenParameterList)
				{
					break;
				}

				++index;
			}

			return index;
		}

		// Outcome of the first checks on a struct member declaration.
		enum class MemberStatus
		{
			PROCEED, // an ordinary data member: keep reading it
			NOT_A_MEMBER, // static, using, nested type, ...: the declaration is not a data member
			FINISHED, // already dealt with (skipped, or an error was reported)
		};

		// The `META_PROPERTY(...)` or `//[[meta::property...]]` tags waiting for the member declared below them.
		struct PendingProperty
		{
			std::vector<Attribute> m_Attributes;
			std::vector<TagCheck> m_TagChecks; // from comment tags
			bool m_HasTag = false;
			const Token* m_Tag = nullptr;
			// tag spelling for messages
			std::string m_TagName = std::string(TAG_PROPERTY);
		};

		// Where a member declaration in a struct body ends, and whether it is a function.
		struct MemberExtent
		{
			size_t m_End = 0;
			bool m_IsFunction = false;
		};

		struct HeaderParser
		{
			const std::vector<Token>& m_Tokens;
			FileModel& m_Model;
			size_t m_Position = 0;
			std::vector<Scope> m_Scopes{};
			// tag of the declaration being parsed, for messages: META_STRUCT or meta::struct
			std::string m_TagName{};

			const Token& Peek(size_t ahead = 0) const
			{
				const size_t at = m_Position + ahead;

				return at < m_Tokens.size() ? m_Tokens[at] : m_Tokens.back();
			}

			void ReportError(const Token& at, std::string message)
			{
				Diagnostic diagnostic;
				diagnostic.m_Line = at.m_Line;
				diagnostic.m_Column = at.m_Column;
				diagnostic.m_Message = std::move(message);
				m_Model.m_Diagnostics.push_back(std::move(diagnostic));
			}

			std::string CurrentNamespace() const
			{
				std::string namespaceName;

				for (const Scope& scope : m_Scopes)
				{
					if (!scope.m_Name.empty())
					{
						if (!namespaceName.empty())
						{
							namespaceName += "::";
						}

						namespaceName += scope.m_Name;
					}
				}

				return namespaceName;
			}

			bool IsAtNamespaceScope() const
			{
				for (const Scope& s : m_Scopes)
				{
					if (!s.m_IsNamespace)
					{
						return false;
					}
				}

				return true;
			}

			bool IsInAnonymousNamespace() const
			{
				for (const Scope& s : m_Scopes)
				{
					if (s.m_IsAnonymous)
					{
						return true;
					}
				}

				return false;
			}

			// Index of the token matching the opener at `open` ('(' '[' '{'), or END's index when unbalanced.
			size_t FindClosingBracket(size_t open) const
			{
				const char opener = m_Tokens[open].m_Text[0];
				const char closer = opener == '(' ? ')' : opener == '[' ? ']' : '}';
				int depth = 0;

				for (size_t i = open; i < m_Tokens.size(); ++i)
				{
					const Token& token = m_Tokens[i];

					if (token.m_Type == TokenType::END_OF_TEXT)
					{
						return i;
					}

					const bool isOpener = token.Is(opener);
					const bool isCloser = token.Is(closer);
					const bool isFinalCloser = isCloser && depth == 1;

					if (isFinalCloser)
					{
						return i;
					}

					if (isOpener)
					{
						++depth;
					}
					else if (isCloser)
					{
						--depth;
					}
				}

				return m_Tokens.size() - 1;
			}

			// Parses `( a, b.c, key = value )` at m_Position into attributes; m_Position ends after ')'.
			bool ParseTagArguments(const Token& tag, std::vector<Attribute>& out)
			{
				if (!Peek().Is('('))
				{
					ReportError
					(
						tag,
						std::string(tag.m_Text) + " needs an argument list, e.g. " + std::string(tag.m_Text) + "()"
					);

					return false;
				}

				const size_t open = m_Position;
				const size_t close = FindClosingBracket(open);

				if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
				{
					ReportError(tag, "unbalanced parentheses in " + std::string(tag.m_Text) + "(...)");

					m_Position = close;

					return false;
				}

				size_t itemBegin = open + 1;
				int depth = 0;

				for (size_t i = open + 1; i <= close; ++i)
				{
					const Token& token = m_Tokens[i];

					const bool isOpening = IsOpeningBracket(token);
					const bool isClosing = IsClosingBracket(token);
					const bool isComma = token.Is(',');
					const bool isLastToken = i == close;

					if (isOpening)
					{
						++depth;
					}
					else if (isClosing && !isLastToken)
					{
						--depth;
					}

					if (!isLastToken && (depth != 0 || !isComma))
					{
						continue;
					}

					if (i > itemBegin)
					{
						ReadTagArgument(tag, itemBegin, i, out);
					}

					itemBegin = i + 1;
				}

				m_Position = close + 1;

				return true;
			}

			// Reads the tokens [first, last) as `key` or `key = value` and appends the attribute to `out`; an empty key is an error.
			void ReadTagArgument(const Token& tag, size_t first, size_t last, std::vector<Attribute>& out)
			{
				const Token* firstToken = &m_Tokens[first];
				const Token* lastToken = &m_Tokens[last];
				const Token* equalsToken = FindEqualsToken(firstToken, lastToken);
				Attribute attribute;

				if (equalsToken)
				{
					attribute.m_Key = JoinTokens(firstToken, equalsToken);
					attribute.m_Value = JoinTokens(equalsToken + 1, lastToken);
				}
				else
				{
					attribute.m_Key = JoinTokens(firstToken, lastToken);
				}

				if (attribute.m_Key.empty())
				{
					ReportError(*firstToken, "empty attribute name in " + std::string(tag.m_Text) + "(...)");

					return;
				}

				out.push_back(std::move(attribute));
			}

			// Skips leading [[...]] and alignas(...) at m_Position.
			void SkipDeclarationAttributes()
			{
				while (true)
				{
					const bool isSquareStart = Peek().Is('[');
					const bool isSecondSquare = Peek(1).Is('[');
					const bool isAlignas = Peek().Is("alignas");
					const bool isParenthesisNext = Peek(1).Is('(');

					if (isSquareStart && isSecondSquare)
					{
						m_Position = FindClosingBracket(m_Position) + 1;
					}
					else if (isAlignas && isParenthesisNext)
					{
						m_Position = FindClosingBracket(m_Position + 1) + 1;
					}
					else
					{
						return;
					}
				}
			}

			void ParseNamespaceDeclaration();
			void ParseTopLevelCommentTag(const Token& tag);
			void ParseTopLevelMacroTag(const Token& tag);
			bool PlaceHLSLField
			(
				const Token& tag,
				const TypeDeclaration& declaration,
				bool isStructured,
				FieldDeclaration& field,
				uint32_t& offset,
				std::string& source
			);
			void BuildHLSL(const Token& tag, TypeDeclaration& declaration);
			void FinishTaggedDeclaration(const Token& tag, const std::string& tagName, TypeDeclaration& declaration);
			bool CheckStructKeyword(const Token& tag);

			// Moves m_Position past the //[[...]] comments of other tools between a tag and what it is for.
			void SkipForeignCommentTags();
			bool ParseStructName(TypeDeclaration& declaration);
			void ReadCommentPropertyTag(const Token& token, const TypeDeclaration& declaration, PendingProperty& pending);
			size_t ReadMacroPropertyTag(size_t index, PendingProperty& pending);
			bool ConsumeStructBodyNoise(size_t& index, const TypeDeclaration& declaration, PendingProperty& pending);
			MemberExtent ScanMemberExtent(size_t begin, size_t close) const;
			bool IsMacroPrefixGroup(size_t open, size_t afterGroup) const;
			void FinishMemberDeclaration
			(
				size_t begin,
				const MemberExtent& extent,
				TypeDeclaration& declaration,
				PendingProperty& pending
			);
			void ParseStructMembers(size_t open, size_t close, TypeDeclaration& declaration, PendingProperty& pending);
			void ParseTaggedStruct(const Token& tag, TypeDeclaration& declaration);
			size_t SkipLeadingAttributes(size_t begin, size_t end) const;
			bool IsInitialiserOfKeywordMember(size_t begin, size_t open) const;
			bool IsNestedTypeDefinition(size_t begin, size_t end, const TypeDeclaration& declaration);
			bool IsAnonymousRecord(size_t typeStart, size_t end) const;
			MemberStatus ClassifyMemberStart
			(
				size_t& typeStart,
				size_t end,
				const std::vector<Attribute>& pending,
				const TypeDeclaration& declaration
			);
			bool ReportDecltypeMember(size_t begin, size_t end, const TypeDeclaration& declaration);
			bool FindDeclaratorEnd(size_t begin, size_t end, const TypeDeclaration& declaration, size_t& declaratorEnd);
			bool ReportInitializerComma(size_t declaratorEnd, size_t end, const TypeDeclaration& declaration);
			bool ReadArraySuffix
			(
				size_t typeStart,
				size_t& nameIndex,
				FieldDeclaration& field,
				const TypeDeclaration& declaration
			);
			bool ReadDeclaratorName
			(
				size_t typeStart,
				size_t end,
				size_t declaratorEnd,
				FieldDeclaration& field,
				const TypeDeclaration& declaration,
				size_t& nameIndex
			);
			bool CheckQualifiers
			(
				size_t typeStart,
				size_t nameIndex,
				const FieldDeclaration& field,
				const TypeDeclaration& declaration
			);
			bool ReadStdArray
			(
				const Token* typeBegin,
				const Token* typeEnd,
				FieldDeclaration& field,
				const TypeDeclaration& declaration
			);
			bool ReadFieldType
			(
				size_t typeStart,
				size_t nameIndex,
				const std::vector<Attribute>& pending,
				FieldDeclaration& field,
				const TypeDeclaration& declaration
			);
			bool ParseMember
			(
				size_t begin,
				size_t end,
				const std::vector<Attribute>& pendingAttributes,
				TypeDeclaration& declaration
			);
			bool ParseEnumHead(const Token& tag, TypeDeclaration& declaration);
			size_t SkipEnumeratorValue(size_t index, size_t close) const;
			void ParseEnumerators(size_t close, TypeDeclaration& declaration);
			void ParseTaggedEnum(const Token& tag, TypeDeclaration& declaration);
			void Run();
		};

		// namespace a::b {   |   namespace {   |   namespace x = y;   at m_Position: opens a scope or skips the alias.
		void HeaderParser::ParseNamespaceDeclaration()
		{
			size_t i = m_Position + 1;
			std::string name;

			while (true)
			{
				const Token& nameToken = m_Tokens[i];
				const bool isIdentifier = nameToken.m_Type == TokenType::IDENTIFIER;
				const bool isScope = nameToken.Is("::");

				if (!isIdentifier && !isScope)
				{
					break;
				}

				name.append(nameToken.m_Text);
				++i;
			}

			if (!m_Tokens[i].Is('{'))
			{
				m_Position = i;

				return;
			}

			Scope scope;
			scope.m_IsNamespace = true;
			scope.m_IsAnonymous = name.empty();
			scope.m_Name = std::move(name);
			m_Scopes.push_back(std::move(scope));
			m_Position = i + 1;
		}

		// A `//[[meta::...]]` comment tag outside any struct body (m_Position is on it): starts a tagged struct or enum.
		void HeaderParser::ParseTopLevelCommentTag(const Token& tag)
		{
			++m_Position;
			CommentTag parsed;
			bool isOurs = false;
			const std::string error = ParseCommentTag(tag.m_Text, isOurs, parsed);

			if (!isOurs)
			{
				return;
			}

			if (!error.empty())
			{
				ReportError(tag, error);

				return;
			}

			if (parsed.m_Name == "property")
			{
				ReportError(tag, "meta::property outside a meta::struct body");

				return;
			}

			TypeDeclaration declaration;
			declaration.m_RecordType = parsed.m_Name == "struct" ? DeclarationType::STRUCT : DeclarationType::ENUM;
			declaration.m_Line = tag.m_Line;
			declaration.m_Attributes = DesignatorsToAttributes(parsed.m_Designators);
			declaration.m_TagChecks.push_back(TagCheck
			{
				.m_Type = parsed.m_Type,
				.m_Designators = parsed.m_Designators,
				.m_Line = tag.m_Line,
			});

			FinishTaggedDeclaration(tag, "meta::" + parsed.m_Name, declaration);
		}

		// A `META_...` identifier outside any struct body (m_Position is on it): starts a tagged struct or enum, or reports a stray tag.
		void HeaderParser::ParseTopLevelMacroTag(const Token& tag)
		{
			++m_Position;

			if (tag.m_Text == TAG_PROPERTY)
			{
				ReportError(tag, "META_PROPERTY outside a META_STRUCT body");
				std::vector<Attribute> ignored;
				ParseTagArguments(tag, ignored);

				return;
			}

			if (tag.m_Text != TAG_STRUCT && tag.m_Text != TAG_ENUM)
			{
				// META_ is reserved for tags, so a misspelt one (META_STRCT) is an error.
				ReportError(tag, "unknown tag " + std::string(tag.m_Text) + " (known: META_STRUCT, META_ENUM, META_PROPERTY)");

				return;
			}

			TypeDeclaration declaration;
			declaration.m_RecordType = tag.m_Text == TAG_STRUCT ? DeclarationType::STRUCT : DeclarationType::ENUM;
			declaration.m_Line = tag.m_Line;

			if (!ParseTagArguments(tag, declaration.m_Attributes))
			{
				return;
			}

			FinishTaggedDeclaration(tag, std::string(tag.m_Text), declaration);
		}

		void HeaderParser::Run()
		{
			while (Peek().m_Type != TokenType::END_OF_TEXT)
			{
				const Token& token = Peek();

				if (token.m_Type == TokenType::PREPROCESSOR)
				{
					++m_Position;
				}
				else if (token.Is("namespace"))
				{
					ParseNamespaceDeclaration();
				}
				else if (token.Is('{'))
				{
					m_Scopes.push_back(Scope{});
					++m_Position;
				}
				else if (token.Is('}'))
				{
					if (!m_Scopes.empty())
					{
						m_Scopes.pop_back();
					}

					++m_Position;
				}
				else if (token.m_Type == TokenType::COMMENT_TAG)
				{
					ParseTopLevelCommentTag(token);
				}
				else if (IsTagMacroToken(token))
				{
					ParseTopLevelMacroTag(token);
				}
				else
				{
					++m_Position;
				}
			}
		}

		// Lays out one member of a `.Hlsl = true` struct: checks it maps to an HLSL type, advances `offset` past it with constant
		// buffer packing, stores the member offset and appends its HLSL declaration to `source`. False after reporting an error.
		bool HeaderParser::PlaceHLSLField
		(
			const Token& tag,
			const TypeDeclaration& declaration,
			bool isStructured,
			FieldDeclaration& field,
			uint32_t& offset,
			std::string& source
		)
		{
			const uint32_t vectorWidth = HLSLArrayVectorWidth(field);

			if (field.m_ContainerType != ContainerType::NONE && vectorWidth == 0)
			{
				ReportError
				(
					tag,
					"Hlsl struct " + declaration.m_Name + ": member " + field.m_Name +
						" is a vector or an array that is not 2 to 4 scalars long, not supported yet"
				);

				return false;
			}

			const HLSLType* found = FindHLSLType(field.m_Type);

			if (!found)
			{
				ReportError
				(
					tag,
					"Hlsl struct " + declaration.m_Name + ": member " + field.m_Name + " has type " + field.m_Type +
						", which has no HLSL mapping"
				);

				return false;
			}

			std::string hlslTypeName = found->m_HlslName;
			uint32_t memberSize = found->m_Size;

			if (vectorWidth != 0)
			{
				if (found->m_Size != HLSL_SCALAR_SIZE)
				{
					ReportError
					(
						tag,
						"Hlsl struct " + declaration.m_Name + ": member " + field.m_Name + " is an array of " + field.m_Type +
							", only f32, i32 and u32 arrays map to vectors"
					);

					return false;
				}

				hlslTypeName += std::to_string(vectorWidth);
				memberSize = HLSL_SCALAR_SIZE * vectorWidth;
			}

			const uint32_t rowOffset = offset % HLSL_ROW_SIZE;

			if (!isStructured &&
				(memberSize >= HLSL_ROW_SIZE ||
					(rowOffset != 0 && rowOffset + memberSize > HLSL_ROW_SIZE)))
			{
				offset = RoundUpToHLSLRow(offset);
			}

			field.m_HlslOffset = offset;
			offset += memberSize;
			source.append("    ")
				.append(hlslTypeName)
				.append(" ")
				.append(field.m_Name)
				.append(";\n");

			return true;
		}

		// For a struct tagged .Hlsl = true: maps each member to its HLSL type, lays them out with constant buffer packing (4-byte
		// scalars, vectors stay inside one 16-byte row, matrices start a row), stores the offsets and size for the generated
		// static_asserts and the HLSL text as the type attribute HlslSource.
		void HeaderParser::BuildHLSL(const Token& tag, TypeDeclaration& declaration)
		{
			std::string hlslName = declaration.m_Name;
			bool isStructured = false;

			for (const Attribute& attribute : declaration.m_Attributes)
			{
				if (attribute.m_Key == "HlslName")
				{
					std::string unquoted = Unquote(attribute.m_Value);

					if (!unquoted.empty())
					{
						hlslName = std::move(unquoted);
					}
				}

				if (attribute.m_Key == "HlslStructured" && attribute.m_Value == "true")
				{
					isStructured = true;
				}
			}

			std::string source = "struct " + hlslName + "\n{\n";
			uint32_t offset = 0;

			for (FieldDeclaration& field : declaration.m_Fields)
			{
				if (!PlaceHLSLField(tag, declaration, isStructured, field, offset, source))
				{
					return;
				}
			}

			source += "};\n";
			declaration.m_HlslSize = isStructured ? offset : RoundUpToHLSLRow(offset);

			if (declaration.m_HlslSize == 0)
			{
				ReportError(tag, "Hlsl struct " + declaration.m_Name + " has no members");

				return;
			}

			Attribute generated;
			generated.m_Key = "HlslSource";
			generated.m_Value = std::move(source);
			declaration.m_Attributes.push_back(std::move(generated));
		}

		void HeaderParser::FinishTaggedDeclaration(const Token& tag, const std::string& tagName, TypeDeclaration& declaration)
		{
			if (!IsAtNamespaceScope())
			{
				ReportError(tag, tagName +
					" inside a type or function body: tagged types must be declared at namespace scope");

				return;
			}

			if (IsInAnonymousNamespace())
			{
				ReportError
				(
					tag,
					"tagged types cannot live in an anonymous namespace (the generated .meta.cpp cannot name them)"
				);

				return;
			}

			m_TagName = tagName;
			declaration.m_Namespace = CurrentNamespace();
			const size_t errorsBefore = m_Model.m_Diagnostics.size();

			if (declaration.m_RecordType == DeclarationType::STRUCT)
			{
				ParseTaggedStruct(tag, declaration);
			}
			else
			{
				ParseTaggedEnum(tag, declaration);
			}

			const bool isParseClean = m_Model.m_Diagnostics.size() == errorsBefore;
			const bool isStruct = declaration.m_RecordType == DeclarationType::STRUCT;

			if (isParseClean && isStruct)
			{
				for (const Attribute& attribute : declaration.m_Attributes)
				{
					if (attribute.m_Key == "Hlsl" && attribute.m_Value == "true")
					{
						BuildHLSL(tag, declaration);
						break;
					}
				}
			}

			if (m_Model.m_Diagnostics.size() == errorsBefore)
			{
				m_Model.m_Types.push_back(std::move(declaration));
			}
		}

		void HeaderParser::SkipForeignCommentTags()
		{
			while (IsForeignCommentTag(Peek()))
			{
				++m_Position;
			}
		}

		// Checks that a struct or class definition follows the tag (m_Position stays on it); reports and returns false otherwise.
		bool HeaderParser::CheckStructKeyword(const Token& tag)
		{
			SkipForeignCommentTags();
			const Token& next = Peek();

			if (next.m_Type == TokenType::END_OF_TEXT)
			{
				ReportError(tag, m_TagName + " at the end of the file: no declaration follows");

				return false;
			}

			if (next.m_Type == TokenType::PREPROCESSOR)
			{
				ReportError(next, m_TagName +
					" must be followed by a struct or class definition, found a preprocessor line");

				return false;
			}

			if (next.Is("template"))
			{
				ReportError
				(
					next,
					"templates cannot be reflected: tag a concrete struct (e.g. a `using` of the instantiation is not "
					"supported either)"
				);

				return false;
			}

			const bool isStructKeyword = next.Is("struct");
			const bool isClassKeyword = next.Is("class");

			if (!isStructKeyword && !isClassKeyword)
			{
				ReportError
				(
					next,
					m_TagName + " must be followed by a struct or class definition, found '" + std::string(next.m_Text) +
						"' (a macro that expands to a type cannot be reflected)"
				);

				return false;
			}

			return true;
		}

		// Reads `struct|class [[attrs]] Name [final]` and checks the next token opens the body; m_Position ends on the '{'.
		// Reports and returns false for base classes, forward declarations and anything else that is not a definition.
		bool HeaderParser::ParseStructName(TypeDeclaration& declaration)
		{
			const Token& keyword = Peek();
			++m_Position;
			SkipDeclarationAttributes();

			if (Peek().m_Type != TokenType::IDENTIFIER)
			{
				ReportError(Peek(), "expected the struct name after '" + std::string(keyword.m_Text) + "'");

				return false;
			}

			declaration.m_Name = std::string(Peek().m_Text);
			++m_Position;

			if (Peek().Is("final"))
			{
				++m_Position;
			}

			if (Peek().Is(':'))
			{
				ReportError
				(
					Peek(),
					"base classes are not supported by Metagen v1: '" + declaration.m_Name +
						"' (reflect the base as a member instead)"
				);

				return false;
			}

			if (Peek().Is(';'))
			{
				ReportError
				(
					Peek(),
					m_TagName + " on a forward declaration of '" + declaration.m_Name + "': tag the definition"
				);

				return false;
			}

			if (!Peek().Is('{'))
			{
				ReportError(Peek(), "expected '{' after struct " + declaration.m_Name);

				return false;
			}

			return true;
		}

		// A `//[[meta::...]]` comment tag inside a struct body: collects a property tag as pending; anything else is reported.
		void HeaderParser::ReadCommentPropertyTag
		(
			const Token& token,
			const TypeDeclaration& declaration,
			PendingProperty& pending
		)
		{
			CommentTag parsed;
			bool isOurs = false;
			const std::string error = ParseCommentTag(token.m_Text, isOurs, parsed);

			if (!isOurs)
			{
				return;
			}

			if (!error.empty())
			{
				ReportError(token, error);

				return;
			}

			if (parsed.m_Name != "property")
			{
				ReportError
				(
					token,
					"meta::" + parsed.m_Name + " inside struct " + declaration.m_Name +
						": tagged types must be declared at namespace scope"
				);

				return;
			}

			// One property per line is the style: consecutive tags above one member add up.
			if (!pending.m_HasTag)
			{
				pending.m_Attributes.clear();
				pending.m_TagChecks.clear();
			}

			for (Attribute& attribute : DesignatorsToAttributes(parsed.m_Designators))
			{
				pending.m_Attributes.push_back(std::move(attribute));
			}

			pending.m_TagChecks.push_back(TagCheck
			{
				.m_Type = parsed.m_Type,
				.m_Designators = parsed.m_Designators,
				.m_Line = token.m_Line,
			});

			pending.m_HasTag = true;
			pending.m_Tag = &token;
			pending.m_TagName = "meta::property";
		}

		// A META_PROPERTY(...) tag at `index` inside a struct body: replaces the pending tag. Returns the index after the tag.
		size_t HeaderParser::ReadMacroPropertyTag(size_t index, PendingProperty& pending)
		{
			const Token& token = m_Tokens[index];

			if (pending.m_HasTag)
			{
				ReportError(token, "two META_PROPERTY tags in a row: merge them into one");
			}

			m_Position = index + 1;
			pending.m_Attributes.clear();
			pending.m_TagChecks.clear();
			ParseTagArguments(token, pending.m_Attributes);
			pending.m_HasTag = true;
			pending.m_Tag = &token;
			pending.m_TagName = std::string(TAG_PROPERTY);

			return m_Position;
		}

		// Handles the tokens of a struct body that are not part of a member declaration (preprocessor lines, access specifiers,
		// stray ';', property tags, nested tagged types). Returns true when the token at `index` was consumed.
		bool HeaderParser::ConsumeStructBodyNoise(size_t& index, const TypeDeclaration& declaration, PendingProperty& pending)
		{
			const Token& token = m_Tokens[index];

			if (token.m_Type == TokenType::PREPROCESSOR)
			{
				ReportError
				(
					token,
					"preprocessor directive inside " + m_TagName + " " + declaration.m_Name +
						": conditional members cannot be reflected"
				);

				++index;

				return true;
			}

			const bool isAccessSpecifier = IsAccessSpecifier(token);

			if (isAccessSpecifier)
			{
				const bool isColonNext = m_Tokens[index + 1].Is(':');

				if (isColonNext)
				{
					index += 2;

					return true;
				}
			}

			if (token.Is(';'))
			{
				++index;

				return true;
			}

			if (token.m_Type == TokenType::COMMENT_TAG)
			{
				++index;
				ReadCommentPropertyTag(token, declaration, pending);

				return true;
			}

			if (token.Is(TAG_PROPERTY))
			{
				index = ReadMacroPropertyTag(index, pending);

				return true;
			}

			const bool isStructTag = token.Is(TAG_STRUCT);
			const bool isEnumTag = token.Is(TAG_ENUM);

			if (isStructTag || isEnumTag)
			{
				ReportError
				(
					token,
					std::string(token.m_Text) + " inside struct " + declaration.m_Name +
						": tagged types must be declared at namespace scope"
				);

				index = (m_Tokens[index + 1].Is('(') ? FindClosingBracket(index + 1) : index) + 1;

				return true;
			}

			return false;
		}

		// True when the group opened at `open` (closing just before `afterGroup`) is `MACRO(args)` in front of a type: a macro
		// call, not a parameter list.
		bool HeaderParser::IsMacroPrefixGroup(size_t open, size_t afterGroup) const
		{
			const Token& macroName = m_Tokens[open - 1];
			const Token& groupFollower = m_Tokens[afterGroup];
			const Token& followerNext = m_Tokens[afterGroup + 1];
			const bool isFollowerIdentifier = followerNext.m_Type == TokenType::IDENTIFIER;
			const bool isFollowerScope = followerNext.Is("::");
			const bool isFollowerOpenAngle = followerNext.Is('<');
			const bool isNameStart = isFollowerIdentifier || isFollowerScope || isFollowerOpenAngle;

			const bool isPointer = followerNext.Is('*');
			const bool isReference = followerNext.Is('&');
			const bool isRvalueReference = followerNext.Is("&&");
			const bool isTypeSuffix = isPointer || isReference || isRvalueReference;
			const bool isQualifier = IsFunctionQualifier(groupFollower);
			const bool isTypeToken = groupFollower.m_Type == TokenType::IDENTIFIER && !isQualifier;

			return macroName.m_Type == TokenType::IDENTIFIER && isTypeToken && (isNameStart || isTypeSuffix);
		}

		// Finds the end of the member declaration starting at `begin` in a struct body that closes at `close`: its ';', the
		// '}' of a function body, or the next preprocessor line / comment tag. Also tells whether it is a function.
		MemberExtent HeaderParser::ScanMemberExtent(size_t begin, size_t close) const
		{
			MemberExtent extent;
			extent.m_End = close;
			size_t scanIndex = begin;
			int angleDepth = 0;
			bool hasAssignment = false;
			// '(' at the top level before any '=': a function, constructor or operator
			bool hasParenthesis = false;
			// constructor `: m_A(1), m_B{ 2 }` before the body
			bool isInMemberInitializers = false;

			while (scanIndex < close)
			{
				const Token& scanToken = m_Tokens[scanIndex];

				const bool isSemicolon = scanToken.Is(';');
				const bool isOpenAngle = scanToken.Is('<');
				const bool isCloseAngle = scanToken.Is('>');
				const bool isColon = scanToken.Is(':');

				if (scanToken.m_Type == TokenType::PREPROCESSOR || scanToken.m_Type == TokenType::COMMENT_TAG || isSemicolon)
				{
					extent.m_End = scanIndex;
					break;
				}

				if (scanToken.Is("operator"))
				{
					scanIndex = SkipOperatorName(m_Tokens, scanIndex, close);
					continue;
				}

				if (!hasAssignment && isOpenAngle)
				{
					++angleDepth;
				}
				else if (!hasAssignment && isCloseAngle && angleDepth > 0)
				{
					--angleDepth;
				}
				else if (scanToken.Is('='))
				{
					hasAssignment = true;
				}
				else if (isColon && hasParenthesis)
				{
					isInMemberInitializers = true;
				}

				if (scanToken.Is('('))
				{
					// `alignas(16)` and `decltype(expr)` are part of a member's declaration, not a function's parameter list.
					const bool hasPreviousToken = scanIndex > begin;
					const Token& previousToken = hasPreviousToken ? m_Tokens[scanIndex - 1] : scanToken;
					const bool isAlignas = previousToken.Is("alignas");
					const bool isDecltype = previousToken.Is("decltype");
					const bool isDeclarationSpecifier = hasPreviousToken && (isAlignas || isDecltype);

					const size_t afterGroup = FindClosingBracket(scanIndex) + 1;

					// `MACRO(args) Type m_Name;` (an alignment or export macro before a member): a call in front of a type and
					// a name is no parameter list. ClassifyMemberStart reports the member as an error.
					const size_t firstMemberToken = SkipLeadingAttributes(begin, close);
					const bool isFirstGroup = afterGroup + 1 < close && scanIndex == firstMemberToken + 1;
					bool isMacroPrefix = false;

					if (isFirstGroup)
					{
						isMacroPrefix = IsMacroPrefixGroup(scanIndex, afterGroup);
					}

					if (!hasAssignment && angleDepth == 0 && !hasParenthesis && !isDeclarationSpecifier && !isMacroPrefix)
					{
						hasParenthesis = true;
					}

					scanIndex = afterGroup;
					continue;
				}

				if (scanToken.Is('['))
				{
					scanIndex = FindClosingBracket(scanIndex) + 1;
					continue;
				}

				if (scanToken.Is('{'))
				{
					const Token& prev = m_Tokens[scanIndex - 1];
					const bool isPreviousClose = prev.Is(')');
					const bool isPreviousCurly = prev.Is('}');
					const bool isBody =
						hasParenthesis && !hasAssignment && (!isInMemberInitializers || isPreviousClose || isPreviousCurly);

					scanIndex = FindClosingBracket(scanIndex) + 1;

					if (isBody)
					{
						extent.m_IsFunction = true;
						extent.m_End = scanIndex; // functions with a body end at their '}'
						break;
					}

					continue;
				}

				++scanIndex;
			}

			extent.m_IsFunction = extent.m_IsFunction || hasParenthesis;

			return extent;
		}

		// A scanned member declaration: a function drops the pending property tag with an error, a data member is parsed and
		// takes the pending attributes and tag checks.
		void HeaderParser::FinishMemberDeclaration
		(
			size_t begin,
			const MemberExtent& extent,
			TypeDeclaration& declaration,
			PendingProperty& pending
		)
		{
			if (extent.m_IsFunction)
			{
				if (pending.m_HasTag)
				{
					ReportError(*pending.m_Tag, pending.m_TagName + " must be followed by a data member, found a function");

					pending.m_HasTag = false;
				}

				return;
			}

			if (extent.m_End <= begin)
			{
				return;
			}

			const size_t fieldsBefore = declaration.m_Fields.size();

			const bool isParsed = ParseMember(begin, extent.m_End, pending.m_Attributes, declaration);

			if (!isParsed && pending.m_HasTag)
			{
				ReportError(*pending.m_Tag, pending.m_TagName + " must be followed by a data member");
			}

			if (declaration.m_Fields.size() > fieldsBefore)
			{
				declaration.m_Fields.back().m_TagChecks = std::move(pending.m_TagChecks);
			}

			pending.m_HasTag = false;
			pending.m_Attributes.clear();
			pending.m_TagChecks.clear();
		}

		// Members: splits the struct body (tokens open+1 .. close-1) into declarations at top-level ';' (function bodies and
		// nested braces skipped) and parses each one.
		void HeaderParser::ParseStructMembers(size_t open, size_t close, TypeDeclaration& declaration, PendingProperty& pending)
		{
			size_t i = open + 1;

			while (i < close)
			{
				if (ConsumeStructBodyNoise(i, declaration, pending))
				{
					continue;
				}

				const MemberExtent extent = ScanMemberExtent(i, close);
				FinishMemberDeclaration(i, extent, declaration, pending);
				const size_t end = extent.m_End;
				i = end < close && m_Tokens[end].Is(';') ? end + 1 : (end > i ? end : i + 1);
			}

			if (pending.m_HasTag)
			{
				ReportError
				(
					*pending.m_Tag,
					pending.m_TagName + " at the end of struct " + declaration.m_Name + ": no member follows"
				);
			}
		}

		void HeaderParser::ParseTaggedStruct(const Token& tag, TypeDeclaration& declaration)
		{
			const bool hasStructKeyword = CheckStructKeyword(tag);

			if (!hasStructKeyword)
			{
				return;
			}

			const bool hasStructName = ParseStructName(declaration);

			if (!hasStructName)
			{
				return;
			}

			const size_t open = m_Position;
			const size_t close = FindClosingBracket(open);

			if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
			{
				ReportError(Peek(), "unterminated body of struct " + declaration.m_Name);
				m_Position = close;

				return;
			}

			PendingProperty pending;
			ParseStructMembers(open, close, declaration, pending);
			m_Position = close + 1;

			if (!Peek().Is(';'))
			{
				ReportError
				(
					Peek(),
					"expected ';' after the definition of struct " + declaration.m_Name +
						" (declarators after the closing brace are not supported)"
				);
			}
		}

		// Index of the first token of a member declaration after its leading [[...]] / alignas(...).
		size_t HeaderParser::SkipLeadingAttributes(size_t begin, size_t end) const
		{
			size_t index = begin;

			while (index < end)
			{
				const Token& token = m_Tokens[index];
				const bool isSquare = token.Is('[');
				const bool isAlignas = token.Is("alignas");
				// a '[' is never the last token, so the next one exists; for any other token `second` is the token itself
				const Token& second = isSquare ? m_Tokens[index + 1] : token;
				const bool isSecondSquare = second.Is('[');
				const bool isDoubleSquare = isSquare && isSecondSquare;

				if (!isDoubleSquare && !isAlignas)
				{
					break;
				}

				const size_t openIndex = isAlignas ? index + 1 : index;
				index = FindClosingBracket(openIndex) + 1;
			}

			return index;
		}

		// True when the `{` at `open` starts the initialiser of a member declared with a type keyword, `struct Vec3 m_Position{}`
		// or `= {}`: it stands behind `=`, or behind a name that follows a type name instead of the keyword. A `;` inside tells
		// the body of a type with an export macro, `struct API Vec3 { f32 x; }`, from an initialiser.
		bool HeaderParser::IsInitialiserOfKeywordMember(size_t begin, size_t open) const
		{
			if (m_Tokens[open - 1].Is('='))
			{
				return true;
			}

			if (open < begin + 3)
			{
				return false; // `struct {` or `struct Vec3 {`
			}

			for (size_t k = begin; k < open; ++k)
			{
				if (m_Tokens[k].Is(':'))
				{
					return false; // a base class or the underlying type of an enum
				}
			}

			const Token& name = m_Tokens[open - 1];
			const Token& type = m_Tokens[open - 2];
			const bool isFinal = name.Is("final");
			const bool isName = name.m_Type == TokenType::IDENTIFIER && !isFinal;
			const bool isTypeKeyword = IsTypeDefinitionKeyword(type);
			const bool isTypeName = type.m_Type == TokenType::IDENTIFIER && !isTypeKeyword;
			const size_t closeIndex = FindClosingBracket(open);
			bool hasSemicolon = false;

			for (size_t k = open; k < closeIndex; ++k)
			{
				hasSemicolon |= m_Tokens[k].Is(';');
			}

			const bool isTemplate = type.Is('>');

			return isName && !hasSemicolon && (isTypeName || isTemplate);
		}

		// True when a `{` in begin..end opens a nested type definition; reports when a declarator follows its closing brace.
		bool HeaderParser::IsNestedTypeDefinition(size_t begin, size_t end, const TypeDeclaration& declaration)
		{
			for (size_t k = begin; k < end; ++k)
			{
				if (!m_Tokens[k].Is('{'))
				{
					continue;
				}

				if (IsInitialiserOfKeywordMember(begin, k))
				{
					return false;
				}

				const size_t closeIndex = FindClosingBracket(k);

				if (closeIndex + 1 < end)
				{
					ReportError
					(
						m_Tokens[closeIndex + 1],
						"member declared with an inline type definition in " + declaration.m_Name +
							": declare the type first, then the member"
					);
				}

				return true;
			}

			return false;
		}

		// True for `union { ... };` (or struct / class) with no name and no declarator and no `skip`: its members would become
		// members of the enclosing struct, which the reflection cannot express. The caller decides what `skip` does with it.
		bool HeaderParser::IsAnonymousRecord(size_t typeStart, size_t end) const
		{
			const Token& first = m_Tokens[typeStart];

			const bool isRecordKeyword = IsRecordKeyword(first);

			if (!isRecordKeyword || typeStart + 1 >= end)
			{
				return false;
			}

			// `union alignas(16) { ... };` and `struct [[attr]] { ... };` are anonymous too: the brace follows the attributes.
			const size_t brace = SkipLeadingAttributes(typeStart + 1, end);

			if (brace >= end)
			{
				return false;
			}

			if (!m_Tokens[brace].Is('{'))
			{
				return false;
			}

			if (FindClosingBracket(brace) + 1 < end)
			{
				return false;
			}

			return true;
		}

		// First checks of a member declaration: moves `typeStart` past a `struct Foo x;` keyword and rejects what is not a
		// reflected data member (static, using, nested types, skipped, const members, ...).
		MemberStatus HeaderParser::ClassifyMemberStart
		(
			size_t& typeStart,
			size_t end,
			const std::vector<Attribute>& pending,
			const TypeDeclaration& declaration
		)
		{
			if (typeStart >= end)
			{
				return MemberStatus::NOT_A_MEMBER;
			}

			const Token& first = m_Tokens[typeStart];

			for (const char* word : NON_DATA_MEMBER_KEYWORDS)
			{
				if (first.Is(word))
				{
					return MemberStatus::NOT_A_MEMBER;
				}
			}

			if (IsAnonymousRecord(typeStart, end))
			{
				for (const Attribute& attribute : pending)
				{
					if (attribute.m_Key == "skip")
					{
						return MemberStatus::FINISHED; // tagged `skip`: the anonymous type is left out
					}
				}

				ReportError
				(
					first,
					"anonymous " + std::string(first.m_Text) + " in " + declaration.m_Name +
						": its members would join the struct and Metagen cannot reflect them; "
						"name the type and declare a member of it, or tag it skip"
				);

				return MemberStatus::FINISHED;
			}

			if (IsTypeDefinitionKeyword(first))
			{
				// Nested type definition: allowed when nothing is declared with it.
				if (IsNestedTypeDefinition(typeStart, end, declaration))
				{
					return MemberStatus::NOT_A_MEMBER;
				}

				// `struct Foo x;` elaborated type specifier: drop the keyword.
				++typeStart;

				if (typeStart >= end)
				{
					return MemberStatus::NOT_A_MEMBER;
				}
			}

			for (const Attribute& attribute : pending)
			{
				if (attribute.m_Key == "skip")
				{
					// members are reflected by default; `skip` drops one, whatever its type
					return MemberStatus::FINISHED;
				}
			}

			if (IsMemberQualifierKeyword(first))
			{
				ReportError
				(
					first,
					"'" + std::string(first.m_Text) + "' members cannot be reflected (" + declaration.m_Name + ")"
				);

				return MemberStatus::FINISHED;
			}

			// A member cannot start with `name(`: a macro call before the type (ScanMemberExtent let it through as data).
			const Token& head = m_Tokens[typeStart];

			const bool isCallStart = IsCallStart(m_Tokens, typeStart, end);

			// decltype(expr) is a type, not a macro: ReportDecltypeMember gives it its own message.
			const bool isTypeSpecifier = IsDecltypeOrAlignas(head);

			if (head.m_Type == TokenType::IDENTIFIER && isCallStart && !isTypeSpecifier)
			{
				ReportError
				(
					head,
					"'" + std::string(head.m_Text) + "(...)' before a member of " + declaration.m_Name +
						": Metagen cannot read macros there; write alignas(N) or [[...]], or tag the member skip"
				);

				return MemberStatus::FINISHED;
			}

			return MemberStatus::PROCEED;
		}

		// Reports a decltype in the type part of a member (before any initializer); returns true when it did.
		bool HeaderParser::ReportDecltypeMember(size_t begin, size_t end, const TypeDeclaration& declaration)
		{
			for (size_t k = begin; k < end; ++k)
			{
				if (m_Tokens[k].Is("decltype"))
				{
					ReportError
					(
						m_Tokens[k],
						"decltype members cannot be reflected (" + declaration.m_Name +
							"): spell the type, or tag the member skip"
					);

					return true;
				}

				const bool isEquals = m_Tokens[k].Is('=');
				const bool isOpenBrace = m_Tokens[k].Is('{');

				if (isEquals || isOpenBrace)
				{
					break; // the type is over; a decltype in the initializer is fine
				}
			}

			return false;
		}

		// Initializer start: first top-level '=' or '{' (outside template angle brackets), or `end` when there is none.
		// Reports and returns false for several members in one declaration and for bit-fields.
		bool HeaderParser::FindDeclaratorEnd
		(
			size_t begin,
			size_t end,
			const TypeDeclaration& declaration,
			size_t& declaratorEnd
		)
		{
			declaratorEnd = end;
			int angle = 0;

			for (size_t k = begin; k < end; ++k)
			{
				const Token& token = m_Tokens[k];
				const bool isOpenAngle = token.Is('<');
				const bool isCloseAngle = token.Is('>');
				const bool isEquals = token.Is('=');
				const bool isOpenBrace = token.Is('{');
				const bool isOpenParenthesis = token.Is('(');
				const bool isOpenSquare = token.Is('[');
				const bool isComma = token.Is(',');
				const bool isColon = token.Is(':');

				if (isOpenAngle)
				{
					++angle;
				}
				else if (isCloseAngle && angle > 0)
				{
					--angle;
				}
				else if (angle == 0 && (isEquals || isOpenBrace))
				{
					declaratorEnd = k;
					break;
				}

				if (isOpenParenthesis || isOpenSquare)
				{
					k = FindClosingBracket(k);
				}
				else if (angle == 0 && isComma)
				{
					ReportError
					(
						token,
						"several members in one declaration in " + declaration.m_Name + ": declare one member per line"
					);

					return false;
				}

				if (angle == 0 && isColon)
				{
					ReportError(token, "bit-field members cannot be reflected (" + declaration.m_Name + ")");

					return false;
				}
			}

			return true;
		}

		// `float m_A = 0.0f, m_B = 0.0f;` : the first scan stops at the first '=' or '{', so the second declarator would be dropped
		// silently. Looks for a ',' at the top level of the initializer (brackets and template angles are skipped); returns true
		// when it reported one.
		bool HeaderParser::ReportInitializerComma(size_t declaratorEnd, size_t end, const TypeDeclaration& declaration)
		{
			int initializerAngle = 0;

			for (size_t k = declaratorEnd; k < end; ++k)
			{
				const Token& token = m_Tokens[k];

				const bool isOpening = IsOpeningBracket(token);
				const bool isOpenAngle = token.Is('<');
				const bool isCloseAngle = token.Is('>');
				const bool isComma = token.Is(',');
				const bool hasPreviousToken = k > declaratorEnd;
				const Token& previousToken = hasPreviousToken ? m_Tokens[k - 1] : token;
				const bool isPreviousIdentifier = previousToken.m_Type == TokenType::IDENTIFIER;

				if (isOpening)
				{
					k = FindClosingBracket(k);
				}
				else if (isOpenAngle && hasPreviousToken && isPreviousIdentifier)
				{
					// `Foo<1, 2>::value`: the comma belongs to the template arguments
					++initializerAngle;
				}
				else if (isCloseAngle && initializerAngle > 0)
				{
					--initializerAngle;
				}
				else if (isComma && initializerAngle == 0)
				{
					ReportError
					(
						token,
						"several members in one declaration in " + declaration.m_Name + ": declare one member per line"
					);

					return true;
				}
			}

			return false;
		}

		// C array suffix `name[N]` ending at `nameIndex` (the ']'): stores the count and moves `nameIndex` to the name token.
		// Reports and returns false for unbalanced, multi-dimensional and unsized arrays.
		bool HeaderParser::ReadArraySuffix
		(
			size_t typeStart,
			size_t& nameIndex,
			FieldDeclaration& field,
			const TypeDeclaration& declaration
		)
		{
			size_t open = nameIndex;

			while (open > typeStart)
			{
				const bool isOpenSquare = m_Tokens[open].Is('[');

				if (isOpenSquare)
				{
					break;
				}

				--open;
			}

			if (!m_Tokens[open].Is('['))
			{
				// A `]` with no `[` in this member: without this check the count below would be read backwards.
				ReportError(m_Tokens[nameIndex], "unbalanced ']' in a member of " + declaration.m_Name);

				return false;
			}

			const bool hasPreviousToken = open > typeStart;
			const Token& previousToken = hasPreviousToken ? m_Tokens[open - 1] : m_Tokens[open];
			const bool isPreviousClose = previousToken.Is(']');

			if (hasPreviousToken && isPreviousClose)
			{
				ReportError(m_Tokens[open], "multi-dimensional arrays cannot be reflected (" + declaration.m_Name + ")");

				return false;
			}

			field.m_ContainerType = ContainerType::ARRAY;
			field.m_CountExpression = JoinTokens(&m_Tokens[open + 1], &m_Tokens[nameIndex]);

			if (field.m_CountExpression.empty())
			{
				ReportError(m_Tokens[open], "array member without a size in " + declaration.m_Name);

				return false;
			}

			nameIndex = open - 1;

			return true;
		}

		// Finds the member name just before the initializer (and the array suffix) and stores name and line in `field`.
		// Reports and returns false when the declaration does not read as `Type m_Name`.
		bool HeaderParser::ReadDeclaratorName
		(
			size_t typeStart,
			size_t end,
			size_t declaratorEnd,
			FieldDeclaration& field,
			const TypeDeclaration& declaration,
			size_t& nameIndex
		)
		{
			nameIndex = declaratorEnd - 1;

			const bool isArraySuffix = m_Tokens[nameIndex].Is(']');

			if (isArraySuffix)
			{
				const bool isSuffixRead = ReadArraySuffix(typeStart, nameIndex, field, declaration);

				if (!isSuffixRead)
				{
					return false;
				}
			}

			if (nameIndex < typeStart ||
				nameIndex >= end ||
				m_Tokens[nameIndex].m_Type != TokenType::IDENTIFIER ||
				nameIndex == typeStart)
			{
				ReportError
				(
					m_Tokens[typeStart],
					"cannot read this member declaration in " + declaration.m_Name + " (expected `Type m_Name;`)"
				);

				return false;
			}

			field.m_Name = std::string(m_Tokens[nameIndex].m_Text);
			field.m_Line = m_Tokens[nameIndex].m_Line;

			return true;
		}

		// Rejects pointer, reference and const/volatile members in the type part; false after reporting.
		bool HeaderParser::CheckQualifiers
		(
			size_t typeStart,
			size_t nameIndex,
			const FieldDeclaration& field,
			const TypeDeclaration& declaration
		)
		{
			for (size_t k = typeStart; k < nameIndex; ++k)
			{
				const bool isPointer = m_Tokens[k].Is('*');
				const bool isReference = m_Tokens[k].Is('&');
				const bool isConst = m_Tokens[k].Is("const");
				const bool isVolatile = m_Tokens[k].Is("volatile");

				if (isPointer || isReference)
				{
					ReportError
					(
						m_Tokens[k],
						"pointer and reference members cannot be reflected: " + declaration.m_Name + "::" + field.m_Name +
							" (tag it META_PROPERTY(skip))"
					);

					return false;
				}

				if (isConst || isVolatile)
				{
					ReportError(m_Tokens[k], "const members cannot be reflected: " + declaration.m_Name + "::" + field.m_Name);

					return false;
				}
			}

			return true;
		}

		// `std::array<T, N>` (typeBegin..typeEnd): the last top-level comma separates the element type and the count.
		bool HeaderParser::ReadStdArray
		(
			const Token* typeBegin,
			const Token* typeEnd,
			FieldDeclaration& field,
			const TypeDeclaration& declaration
		)
		{
			const Token* comma = nullptr;
			int depth = 0;

			for (const Token* p = typeBegin + STD_CONTAINER_ARGUMENTS_OFFSET; p != typeEnd - 1; ++p)
			{
				const bool isOpenAngle = p->Is('<');
				const bool isOpenParenthesis = p->Is('(');
				const bool isCloseAngle = p->Is('>');
				const bool isCloseParenthesis = p->Is(')');
				const bool isComma = p->Is(',');

				if (isOpenAngle || isOpenParenthesis)
				{
					++depth;
				}
				else if (isCloseAngle || isCloseParenthesis)
				{
					--depth;
				}
				else if (depth == 0 && isComma)
				{
					comma = p;
				}
			}

			if (!comma)
			{
				ReportError(*typeBegin, "cannot read std::array arguments of " + declaration.m_Name + "::" + field.m_Name);

				return false;
			}

			field.m_ContainerType = ContainerType::ARRAY;
			field.m_Type = JoinTokens(typeBegin + STD_CONTAINER_ARGUMENTS_OFFSET, comma);
			field.m_CountExpression = JoinTokens(comma + 1, typeEnd - 1);

			return true;
		}

		// Reads the member type (tokens typeStart..nameIndex-1) into `field`: std::vector / std::array containers, a
		// META_PROPERTY(type = ...) override, and rejects other templates. False after reporting.
		bool HeaderParser::ReadFieldType
		(
			size_t typeStart,
			size_t nameIndex,
			const std::vector<Attribute>& pending,
			FieldDeclaration& field,
			const TypeDeclaration& declaration
		)
		{
			const Token* typeBegin = &m_Tokens[typeStart];
			const Token* typeEnd = &m_Tokens[nameIndex];
			const bool isPlain = field.m_ContainerType == ContainerType::NONE;
			const bool isStdVector = IsStdContainer(typeBegin, typeEnd, "vector");
			const bool isStdArray = IsStdContainer(typeBegin, typeEnd, "array");

			if (!isPlain && isStdVector)
			{
				ReportError
				(
					*typeBegin,
					"arrays of std::vector cannot be reflected (" + declaration.m_Name + "::" + field.m_Name + ")"
				);

				return false;
			}

			if (isPlain && isStdVector)
			{
				field.m_ContainerType = ContainerType::VECTOR;
				field.m_Type = JoinTokens(typeBegin + STD_CONTAINER_ARGUMENTS_OFFSET, typeEnd - 1);
			}
			else if (isPlain && isStdArray)
			{
				if (!ReadStdArray(typeBegin, typeEnd, field, declaration))
				{
					return false;
				}
			}
			else
			{
				field.m_Type = JoinTokens(typeBegin, typeEnd);
			}

			for (const Attribute& attribute : pending)
			{
				const bool hasValue = !attribute.m_Value.empty();

				if (attribute.m_Key == "type" && hasValue)
				{
					// META_PROPERTY(type = Vec4) for aliases the registry cannot see
					field.m_Type = attribute.m_Value;
				}
			}

			const bool hasTemplateBracket = field.m_Type.find('<') != std::string::npos;
			const bool isStdString = field.m_Type.rfind("std::string", 0) == 0;

			if (hasTemplateBracket && !isStdString)
			{
				ReportError
				(
					*typeBegin,
					"template type '" + field.m_Type + "' in " + declaration.m_Name + "::" + field.m_Name +
						" cannot be reflected (supported containers: std::vector, std::array; tag it META_PROPERTY(skip))"
				);

				return false;
			}

			return true;
		}

		// Returns false when the declaration is not a data member (static, using, nested type, ...).
		bool HeaderParser::ParseMember
		(
			size_t begin,
			size_t end,
			const std::vector<Attribute>& pending,
			TypeDeclaration& declaration
		)
		{
			size_t typeStart = SkipLeadingAttributes(begin, end);
			const MemberStatus status = ClassifyMemberStart(typeStart, end, pending, declaration);

			if (status != MemberStatus::PROCEED)
			{
				return status == MemberStatus::FINISHED;
			}

			size_t declaratorEnd = end;
			size_t nameIndex = 0;
			FieldDeclaration field;
			field.m_Attributes = pending;

			// Every check below reports its own error and ends the declaration (still a data member, so true).
			const bool hasDecltype = ReportDecltypeMember(typeStart, end, declaration);

			if (hasDecltype)
			{
				return true;
			}

			const bool isDeclaratorEndFound = FindDeclaratorEnd(typeStart, end, declaration, declaratorEnd);

			if (!isDeclaratorEndFound)
			{
				return true;
			}

			const bool hasInitializerComma = ReportInitializerComma(declaratorEnd, end, declaration);

			if (hasInitializerComma)
			{
				return true;
			}

			const bool isNameRead = ReadDeclaratorName(typeStart, end, declaratorEnd, field, declaration, nameIndex);

			if (!isNameRead)
			{
				return true;
			}

			const bool areQualifiersValid = CheckQualifiers(typeStart, nameIndex, field, declaration);

			if (!areQualifiersValid)
			{
				return true;
			}

			const bool isTypeRead = ReadFieldType(typeStart, nameIndex, pending, field, declaration);

			if (isTypeRead)
			{
				declaration.m_Fields.push_back(std::move(field));
			}

			return true;
		}

		// Reads `enum [class|struct] [[attrs]] Name [: Underlying]` and checks the next token opens the body; m_Position ends on
		// the '{'. Reports and returns false for anything that is not a named enum definition.
		bool HeaderParser::ParseEnumHead(const Token& tag, TypeDeclaration& declaration)
		{
			SkipForeignCommentTags();
			const Token& next = Peek();

			if (next.m_Type == TokenType::END_OF_TEXT)
			{
				ReportError(tag, m_TagName + " at the end of the file: no declaration follows");

				return false;
			}

			if (!next.Is("enum"))
			{
				ReportError
				(
					next,
					m_TagName + " must be followed by an enum definition, found '" + std::string(next.m_Text) + "'"
				);

				return false;
			}

			++m_Position;

			const bool isClassKeyword = Peek().Is("class");
			const bool isStructKeyword = Peek().Is("struct");

			if (isClassKeyword || isStructKeyword)
			{
				++m_Position;
			}

			SkipDeclarationAttributes();

			if (Peek().m_Type != TokenType::IDENTIFIER)
			{
				ReportError(Peek(), "expected the enum name (anonymous enums cannot be reflected)");

				return false;
			}

			declaration.m_Name = std::string(Peek().m_Text);
			++m_Position;

			if (Peek().Is(':'))
			{
				++m_Position;
				const size_t typeBegin = m_Position;

				while (true)
				{
					const bool isIdentifier = Peek().m_Type == TokenType::IDENTIFIER;
					const bool isScope = Peek().Is("::");

					if (!isIdentifier && !isScope)
					{
						break;
					}

					++m_Position;
				}

				declaration.m_UnderlyingType = JoinTokens(&m_Tokens[typeBegin], &m_Tokens[m_Position]);
			}

			if (Peek().Is(';'))
			{
				ReportError
				(
					Peek(),
					m_TagName + " on an opaque declaration of '" + declaration.m_Name + "': tag the definition"
				);

				return false;
			}

			if (!Peek().Is('{'))
			{
				ReportError(Peek(), "expected '{' after enum " + declaration.m_Name);

				return false;
			}

			return true;
		}

		// Skips `= expr` after an enumerator up to the next top-level ','; returns the index after that comma.
		size_t HeaderParser::SkipEnumeratorValue(size_t index, size_t close) const
		{
			while (index < close)
			{
				const bool isComma = m_Tokens[index].Is(',');

				if (isComma)
				{
					break;
				}

				const bool isOpening = IsOpeningBracket(m_Tokens[index]);

				if (isOpening)
				{
					index = FindClosingBracket(index);
				}

				++index;
			}

			return index + 1;
		}

		// Reads the enumerator names between the body's '{' (at m_Position) and its closing '}' at `close`.
		void HeaderParser::ParseEnumerators(size_t close, TypeDeclaration& declaration)
		{
			size_t i = m_Position + 1;

			while (i < close)
			{
				const Token& token = m_Tokens[i];

				if (token.m_Type == TokenType::PREPROCESSOR)
				{
					ReportError(token, "preprocessor directive inside " + m_TagName + " " + declaration.m_Name);

					++i;
					continue;
				}

				if (IsForeignCommentTag(token))
				{
					++i;
					continue;
				}

				if (token.m_Type != TokenType::IDENTIFIER)
				{
					ReportError
					(
						token,
						"expected an enumerator name in " + declaration.m_Name + ", found '" + std::string(token.m_Text) + "'"
					);

					break;
				}

				EnumeratorDeclaration value;
				value.m_Name = std::string(token.m_Text);
				value.m_Line = token.m_Line;
				declaration.m_Enumerators.push_back(std::move(value));
				i = SkipEnumeratorValue(i + 1, close);
			}
		}

		void HeaderParser::ParseTaggedEnum(const Token& tag, TypeDeclaration& declaration)
		{
			if (!ParseEnumHead(tag, declaration))
			{
				return;
			}

			const size_t close = FindClosingBracket(m_Position);

			if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
			{
				ReportError(Peek(), "unterminated body of enum " + declaration.m_Name);
				m_Position = close;

				return;
			}

			ParseEnumerators(close, declaration);
			m_Position = close + 1;

			if (!Peek().Is(';'))
			{
				ReportError(Peek(), "expected ';' after the definition of enum " + declaration.m_Name);
			}
		}
	} // namespace

	bool HasHeaderTags(std::string_view text)
	{
		// memchr for 'M' then compare: libc memchr is vectorised on every toolchain we build with.
		const char* p = text.data();
		const char* end = p + text.size();

		while (p + TAG_PREFIX.size() <= end)
		{
			const void* hit = std::memchr(p, 'M', static_cast<size_t>(end - p) - (TAG_PREFIX.size() - 1));

			if (!hit)
			{
				return false;
			}

			p = static_cast<const char*>(hit);

			if (std::memcmp(p, TAG_PREFIX.data(), TAG_PREFIX.size()) == 0)
			{
				return true;
			}

			++p;
		}

		return false;
	}

	FileModel ParseHeader(std::string_view text)
	{
		FileModel model;
		const bool hasCommentTags = HasCommentTags(text);

		const bool hasMetaTags = hasCommentTags ? true : HasHeaderTags(text);

		if (!hasMetaTags)
		{
			return model;
		}

		METAGEN_ZONE("parse");
		LexResult lex;
		{
			METAGEN_ZONE("lex");
			lex = Tokenize(text, false, hasCommentTags);
		}
		if (lex.m_ErrorMessage)
		{
			Diagnostic d;
			d.m_Line = lex.m_ErrorLine;
			d.m_Message = lex.m_ErrorMessage;
			model.m_Diagnostics.push_back(d);

			return model;
		}

		RemoveMemberAnnotations(lex.m_Tokens);
		HeaderParser parser{ .m_Tokens = lex.m_Tokens, .m_Model = model };
		parser.Run();

		return model;
	}
} // namespace metagen
