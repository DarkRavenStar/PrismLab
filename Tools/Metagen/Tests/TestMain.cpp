// Tools/Metagen/Tests/TestMain.cpp
// metagen tests: golden outputs, malformed inputs, fuzz-ish random inputs, driver (cache, write-if-changed, check).
//
// USAGE: MetagenTests [doctest options]   (doctest: -ltc lists the cases, -tc=<name> runs one)
// The tests folder is compiled in (METAGEN_TESTS_DIR). METAGEN_UPDATE_GOLDEN=1 in the environment rewrites the golden .expected
// files instead of comparing; review the git diff afterwards.
// Golden files: Golden/<input>.table.expected next to every Golden/<input>. Malformed files: Malformed/*, each
// with `// expect: <text>` lines that must all appear in the reported errors.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <CppScan.h>
#include <doctest/doctest.h>

#include "Lexer.h"
#include "Metagen.h"

namespace fs = std::filesystem;

namespace
{
// A check with a printf-style message: failures are doctest failures (FAIL_CHECK keeps the test running).
#define CHECK_FMT(cond, ...)                                               \
	do                                                                     \
	{                                                                      \
		if (!(cond))                                                       \
		{                                                                  \
			char checkMessage[1024];                                       \
			std::snprintf(checkMessage, sizeof checkMessage, __VA_ARGS__); \
			FAIL_CHECK(#cond << ": " << checkMessage);                     \
		}                                                                  \
	} while (false)

	// One source line per element, so the test headers read as a column (adjacent string literals would be aligned with spaces).
	std::string JoinLines(const std::vector<std::string>& lines)
	{
		std::string joined;

		for (const std::string& line : lines)
		{
			joined += line;
			joined += '\n';
		}

		return joined;
	}

	std::string ReadFileContents(const fs::path& path)
	{
		std::string text;
		std::FILE* file = std::fopen(path.string().c_str(), "rb");

		if (!file)
		{
			return text;
		}

		char buffer[4096];
		size_t got = 0;

		while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
		{
			text.append(buffer, got);
		}

		std::fclose(file);

		return text;
	}

	void WriteFileContents(const fs::path& path, const std::string& text)
	{
		std::FILE* file = std::fopen(path.string().c_str(), "wb");

		if (file)
		{
			std::fwrite(text.data(), 1, text.size(), file);
			std::fclose(file);
		}
	}

	metagen::FileModel Parse(const fs::path& path, const std::string& text)
	{
		return path.extension() == ".meta" ? metagen::ParseTable(text) : metagen::ParseHeader(text);
	}

	void TestGolden(const fs::path& dir, bool update)
	{
		for (const auto& entry : fs::directory_iterator(dir))
		{
			const fs::path input = entry.path();

			if (input.extension() == ".expected")
			{
				continue;
			}

			const std::string text = ReadFileContents(input);
			const metagen::FileModel model = Parse(input, text);
			CHECK_FMT
			(
				model.m_Diagnostics.empty(),
				"%s: unexpected error: %s (line %u)",
				input.filename().string().c_str(),
				model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str(),
				model.m_Diagnostics.empty() ? 0u : model.m_Diagnostics[0].m_Line
			);

			metagen::EmitOptions options;
			options.m_Target = "golden";
			options.m_IncludePath = input.filename().string();
			options.m_SourcePath = options.m_IncludePath;
			options.m_Stem = metagen::MakeIdentifier(input.stem().string());
			const std::string out = metagen::EmitFile(model, options);
			const fs::path expected = input.string() + ".table.expected";

			if (update)
			{
				WriteFileContents(expected, out);
				continue;
			}

			const std::string want = ReadFileContents(expected);
			CHECK_FMT
			(
				out == want,
				"%s differs from %s (run with METAGEN_UPDATE_GOLDEN=1 and review the diff)",
				input.filename().string().c_str(),
				expected.filename().string().c_str()
			);
		}
	}

	void TestGoldenModel(const fs::path& dir)
	{
		// Spot checks on the parsed model, independent of the emitter's text.
		const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(dir / "Components.h"));

		CHECK_FMT(model.m_Types.size() == 4, "types: %zu", model.m_Types.size());

		if (model.m_Types.size() != 4)
		{
			return;
		}

		CHECK_FMT
		(
			model.m_Types[0].QualifiedName() == "geo::SocketType" &&
			model.m_Types[0].m_Enumerators.size() == 3,
			"%s",
			model.m_Types[0].QualifiedName().c_str()
		);

		CHECK_FMT(model.m_Types[0].m_UnderlyingType == "u8", "%s", model.m_Types[0].m_UnderlyingType.c_str());

		const metagen::TypeDeclaration& type = model.m_Types[2];
		CHECK_FMT(type.QualifiedName() == "scene::nodes::Transform", "%s", type.QualifiedName().c_str());

		CHECK_FMT
		(
			type.m_Attributes.size() == 3 &&
			type.m_Attributes[2].m_Key == "category" &&
			type.m_Attributes[2].m_Value == "\"Scene\"",
			"attrs"
		);

		// m_Scale m_Position m_Bounds m_Layer m_Weights m_Sockets m_Name m_CacheKey (m_UserData skipped)
		CHECK_FMT(type.m_Fields.size() == 8, "fields: %zu", type.m_Fields.size());

		if (type.m_Fields.size() == 8)
		{
			CHECK_FMT
			(
				type.m_Fields[0].m_Attributes.size() == 3 &&
				type.m_Fields[0].m_Attributes[0].m_Key == "ui.drag",
				"m_Scale attrs"
			);

			CHECK_FMT
			(
				type.m_Fields[2].m_ContainerType == metagen::ContainerType::ARRAY &&
				type.m_Fields[2].m_Type == "geo::Vec3" &&
				type.m_Fields[2].m_CountExpression == "2",
				"m_Bounds: %s [%s]",
				type.m_Fields[2].m_Type.c_str(),
				type.m_Fields[2].m_CountExpression.c_str()
			);

			CHECK_FMT
			(
				type.m_Fields[4].m_ContainerType == metagen::ContainerType::ARRAY &&
				type.m_Fields[4].m_CountExpression == "4",
				"m_Weights"
			);

			CHECK_FMT
			(
				type.m_Fields[5].m_ContainerType == metagen::ContainerType::VECTOR &&
				type.m_Fields[5].m_Type == "geo::SocketType",
				"m_Sockets"
			);

			CHECK_FMT(type.m_Fields[6].m_Type == "std::string", "m_Name: %s", type.m_Fields[6].m_Type.c_str());

			CHECK_FMT(type.m_Fields[7].m_Name == "m_CacheKey", "%s", type.m_Fields[7].m_Name.c_str());
		}

		CHECK_FMT
		(
			model.m_Types[3].QualifiedName() == "scene::nodes::Legacy" &&
			model.m_Types[3].m_Enumerators.size() == 2,
			"Legacy"
		);

		const metagen::FileModel n = metagen::ParseTable(ReadFileContents(dir / "Nodes.meta"));
		CHECK_FMT(n.m_Records.size() == 2, "records: %zu", n.m_Records.size());

		if (n.m_Records.size() == 2)
		{
			const metagen::RecordDeclaration& mix = n.m_Records[0];
			CHECK_FMT(mix.m_Type == "node" && mix.m_Name == "Mix" && mix.m_Entries.size() == 5, "Mix");

			CHECK_FMT
			(
				mix.m_Entries[1].m_Key == "inputs" &&
				mix.m_Entries[1].m_Items.size() == 3 &&
				mix.m_Entries[1].m_Items[0].m_Key == "factor" &&
				mix.m_Entries[1].m_Items[0].m_Text == "float" &&
				mix.m_Entries[1].m_Items[0].m_Default == "0.5",
				"Mix inputs"
			);

			CHECK_FMT
			(
				mix.m_Entries[3].m_Type == metagen::MetaValueType::STRING &&
				mix.m_Entries[3].m_Text == "lerp(a, b, factor)",
				"hlsl"
			);

			CHECK_FMT(n.m_Records[1].m_Entries[3].m_Type == metagen::MetaValueType::OBJECT, "Clamp ui");

			CHECK_FMT
			(
				n.m_Records[1].m_Entries[4].m_Items.size() == 3 &&
				n.m_Records[1].m_Entries[4].m_Items[1].m_Text == "-1",
				"tags"
			);
		}
	}

	void TestMalformed(const fs::path& dir)
	{
		for (const auto& entry : fs::directory_iterator(dir))
		{
			const fs::path input = entry.path();
			const std::string text = ReadFileContents(input);
			const metagen::FileModel model = Parse(input, text);
			std::string all;

			for (const metagen::Diagnostic& d : model.m_Diagnostics)
			{
				all += d.m_Message + "\n";
			}

			CHECK_FMT(!model.m_Diagnostics.empty(), "%s: no error reported", input.filename().string().c_str());

			CHECK_FMT(model.m_Types.empty() || model.m_Diagnostics.size() > 0, "%s", input.filename().string().c_str());

			size_t pos = 0;
			int expects = 0;

			while ((pos = text.find("// expect: ", pos)) != std::string::npos)
			{
				pos += 11;
				const size_t end = text.find_first_of("\r\n", pos);
				const std::string want = text.substr(pos, end - pos);
				++expects;
				CHECK_FMT
				(
					all.find(want) != std::string::npos,
					"%s: expected error containing '%s', got:\n%s",
					input.filename().string().c_str(),
					want.c_str(),
					all.c_str()
				);
			}

			CHECK_FMT(expects > 0, "%s has no // expect: line", input.filename().string().c_str());

			for (const metagen::Diagnostic& d : model.m_Diagnostics)
			{
				CHECK_FMT(d.m_Line > 0, "%s: error without a line: %s", input.filename().string().c_str(), d.m_Message.c_str());
			}
		}
	}

	// The scanning rules both lexers share (Tools/Common/CppScan.h): where each kind of element ends.
	void TestSharedScanRules()
	{
		auto scanQuoted = [](std::string_view text)
		{
			return toolscommon::ScanQuoted(text.data(), text.data() + text.size());
		};

		const std::string_view escaped = "\"a\\\"b\" tail";
		toolscommon::ScanResult result = scanQuoted(escaped);
		CHECK_FMT(result.m_IsTerminated && result.m_End == escaped.data() + 6, "escaped quote: ends after the closing quote");

		const std::string_view openLiteral = "'x\ny";
		result = scanQuoted(openLiteral);
		CHECK_FMT(!result.m_IsTerminated && result.m_End == openLiteral.data() + 2, "a literal stops before its newline");

		const std::string_view raw = "\"d(a)\" b)d\" tail";
		result = toolscommon::ScanRawString(raw.data(), raw.data() + raw.size());
		CHECK_FMT
		(
			result.m_IsTerminated && result.m_End == raw.data() + 11,
			"raw string: the closing sequence needs its delimiter"
		);

		const std::string_view openRaw = "\"d(never closed";
		result = toolscommon::ScanRawString(openRaw.data(), openRaw.data() + openRaw.size());
		CHECK_FMT
		(
			!result.m_IsTerminated && !result.m_IsMalformed && result.m_End == openRaw.data() + openRaw.size(),
			"unterminated raw string"
		);

		const std::string_view badRaw = "\"0123456789abcdefg(x)0123456789abcdefg\"";
		result = toolscommon::ScanRawString(badRaw.data(), badRaw.data() + badRaw.size());
		CHECK_FMT(!result.m_IsTerminated && result.m_IsMalformed, "a delimiter over 16 characters is malformed");

		const std::string_view comment = " a * b */ tail";
		result = toolscommon::ScanBlockComment(comment.data(), comment.data() + comment.size());
		CHECK_FMT(result.m_IsTerminated && result.m_End == comment.data() + 9, "block comment ends after */");

		const std::string_view openComment = " a * b";
		result = toolscommon::ScanBlockComment(openComment.data(), openComment.data() + openComment.size());

		CHECK_FMT
		(
			!result.m_IsTerminated && result.m_End == openComment.data() + openComment.size(),
			"unterminated block comment"
		);

		auto numberLength = [](std::string_view text)
		{
			return toolscommon::ScanNumber(text.data(), text.data() + text.size()) - text.data();
		};

		CHECK_FMT
		(
			numberLength("0x1F;") == 4 && numberLength("1'000'000+1") == 9 && numberLength("1.5e+3f,") == 7,
			"number lengths"
		);

		CHECK_FMT(numberLength("1'(") == 1, "a digit separator needs an identifier character after it");

		bool isRaw = false;
		CHECK_FMT
		(
			toolscommon::IsStringPrefix("u8", 2, isRaw) && !isRaw && toolscommon::IsStringPrefix("LR", 2, isRaw) && isRaw,
			"literal prefixes"
		);

		CHECK_FMT
		(
			!toolscommon::IsStringPrefix("VAR", 3, isRaw) &&
			!toolscommon::IsStringPrefix("x", 1, isRaw),
			"not a literal prefix"
		);

		const std::string_view lines = "a\nb\n\nc";
		CHECK_FMT(toolscommon::CountNewlines(lines.data(), lines.data() + lines.size()) == 3, "newline count");
	}

	void TestScanner()
	{
		CHECK_FMT(!metagen::HasHeaderTags("struct A { int m; };"), "no tag");
		CHECK_FMT(metagen::HasHeaderTags("META_STRUCT()"), "tag at start");
		CHECK_FMT(!metagen::HasHeaderTags("META"), "short");
		// A tag-like word inside comments and strings yields no type and no error.
		const metagen::FileModel m =
			metagen::ParseHeader("// META_STRUCT()\nconst char* s = \"META_ENUM()\";\n/* META_STRUCT() */\n");

		CHECK_FMT
		(
			m.m_Types.empty() && m.m_Diagnostics.empty(),
			"comments and strings: %zu types %zu errors",
			m.m_Types.size(),
			m.m_Diagnostics.size()
		);

		// A comment that starts on a directive and ends lines later belongs to it: its apostrophe and brace are text.
		// Quotes, a // comment and a digit separator on a directive start no comment.
		const metagen::FileModel directives = metagen::ParseHeader("#define A 1 /* the renderer's\n   own { limit */ + \\\n 2\n"
																   "#define B \"/*\"\n"
																   "#define C 1 // /*\n"
																   "#define D 1'000 /* one\n line's */\n"
																   "META_STRUCT()\nstruct S\n{\n    int m_A;\n};\n");

		CHECK_FMT
		(
			directives.m_Diagnostics.empty() && directives.m_Types.size() == 1,
			"comments of directives: %zu types %zu errors",
			directives.m_Types.size(),
			directives.m_Diagnostics.size()
		);

		const metagen::FileModel openDirective =
			metagen::ParseHeader("#define A 1 /* open\nMETA_STRUCT()\nstruct S { int m_A; };\n");

		CHECK_FMT(!openDirective.m_Diagnostics.empty(), "a directive's comment without an end is an error");

		// Struct body with only functions: zero fields, no error.
		const metagen::FileModel f = metagen::ParseHeader("META_STRUCT()\nstruct A\n{\n    void F() {}\n    int G();\n};\n");

		CHECK_FMT(f.m_Diagnostics.empty() && f.m_Types.size() == 1 && f.m_Types[0].m_Fields.empty(), "functions only");

		// An Hlsl struct maps a C array of 2 to 4 scalars to the vector of that width, laid out like a constant buffer:
		// float4 at 0, uint at 16, uint3 at 20 (ends the row), float2 at 32; 40 bytes round up to 48.
		const metagen::FileModel v = metagen::ParseHeader
		(
			"//[[meta::struct[.Hlsl = true]]]\nstruct G\n{\n    float m_A[4];\n    unsigned m_B;\n    unsigned m_C[3];\n    float m_D[2];\n};\n"
		);

		CHECK_FMT(v.m_Diagnostics.empty() && v.m_Types.size() == 1, "hlsl vector arrays: %zu errors", v.m_Diagnostics.size());

		if (v.m_Types.size() == 1)
		{
			const metagen::TypeDeclaration& g = v.m_Types[0];
			CHECK_FMT
			(
				g.m_Fields.size() == 4 && g.m_Fields[0].m_HlslOffset == 0 && g.m_Fields[1].m_HlslOffset == 16,
				"array offsets a b"
			);

			CHECK_FMT
			(
				g.m_Fields[2].m_HlslOffset == 20 && g.m_Fields[3].m_HlslOffset == 32 && g.m_HlslSize == 48,
				"array offsets c d size %u",
				g.m_HlslSize
			);

			const std::string& text = g.m_Attributes.back().m_Value;
			CHECK_FMT
			(
				text.find("float4 m_A;") != std::string::npos &&
				text.find("uint3 m_C;") != std::string::npos &&
				text.find("float2 m_D;") != std::string::npos,
				"vector type names"
			);
		}

		// .HlslStructured = true (an element of a StructuredBuffer): 4-byte packing without the 16-byte row rule and no round-up of the
		// size: five uints are 20 bytes (a constant buffer would be 32), and a float2 after a uint starts at 4, not at a new row.
		const metagen::FileModel structured = metagen::ParseHeader("//[[meta::struct[.Hlsl = true, .HlslStructured = true]]]\n"
																   "struct S\n"
																   "{\n"
																   "    unsigned m_A;\n"
																   "    float m_B[3];\n"
																   "    float m_C[2];\n"
																   "};\n");

		CHECK_FMT
		(
			structured.m_Diagnostics.empty() && structured.m_Types.size() == 1,
			"hlsl structured: %zu errors",
			structured.m_Diagnostics.size()
		);

		if (structured.m_Types.size() == 1)
		{
			const metagen::TypeDeclaration& s = structured.m_Types[0];
			CHECK_FMT
			(
				s.m_Fields.size() == 3 &&
				s.m_Fields[1].m_HlslOffset == 4 &&
				s.m_Fields[2].m_HlslOffset == 16 &&
				s.m_HlslSize == 24,
				"structured offsets, size %u",
				s.m_HlslSize
			);
		}

		// Hash: same bytes same hash; one byte differs: different hash; seed matters.
		const std::string a(1000, 'x');
		std::string b = a;
		b[999] = 'y';
		CHECK_FMT(metagen::HashBytes(a.data(), a.size(), 1) == metagen::HashBytes(a.data(), a.size(), 1), "hash stable");

		CHECK_FMT(metagen::HashBytes(a.data(), a.size(), 1) != metagen::HashBytes(b.data(), b.size(), 1), "hash tail");

		CHECK_FMT(metagen::HashBytes(a.data(), a.size(), 1) != metagen::HashBytes(a.data(), a.size(), 2), "hash seed");

		CHECK_FMT
		(
			metagen::MakeIdentifier("my-file.v2") == "my_file_v2" &&
			metagen::MakeIdentifier("2d") == "_2d",
			"identifier"
		);
	}

	// Comment tags: `//[[...]]` lines, behind Tokenize's commentTags flag (ParseHeader turns the flag on when HasCommentTags).
	void TestCommentTagLexer()
	{
		CHECK_FMT(!metagen::HasCommentTags("// plain comment\nint a[4];\n"), "no tag: one '[' and no //[[");

		CHECK_FMT(metagen::HasCommentTags("struct A\n{\n    //[[meta::Property{ .Serialize = true }]]\n"), "tag found");

		CHECK_FMT(!metagen::HasCommentTags("x[[y]]"), "attribute-like brackets without //");

		const char* text = "//[[meta::Struct{}]]\n"
						   "struct A\n"
						   "{\n"
						   "    //[[meta::property[.Serialize = true, .DebugName = \"x\"]]]   \r\n"
						   "    int m_A; //[[not a tag: code before it]]\n"
						   "    // [[not a tag: space after //]]\n"
						   "    /* //[[not a tag: inside a block comment]] */\n"
						   "    const char* m_S = \"//[[not a tag: inside a string]]\";\n"
						   "};\n";
		const metagen::LexResult off = metagen::Tokenize(text, false);
		int offTags = 0;

		for (const metagen::Token& token : off.m_Tokens)
		{
			offTags += token.m_Type == metagen::TokenType::COMMENT_TAG ? 1 : 0;
		}

		CHECK_FMT(offTags == 0 && !off.m_ErrorMessage, "flag off: tags are comments (%d tags)", offTags);

		const metagen::LexResult on = metagen::Tokenize(text, false, true);
		std::vector<const metagen::Token*> tags;

		for (const metagen::Token& token : on.m_Tokens)
		{
			if (token.m_Type == metagen::TokenType::COMMENT_TAG)
			{
				tags.push_back(&token);
			}
		}

		CHECK_FMT
		(
			!on.m_ErrorMessage && tags.size() == 2,
			"flag on: two tags (%zu), error %s",
			tags.size(),
			on.m_ErrorMessage ? on.m_ErrorMessage : "none"
		);

		if (tags.size() == 2)
		{
			CHECK_FMT(tags[0]->m_Text == "meta::Struct{}" && tags[0]->m_Line == 1, "brace form text and line");

			CHECK_FMT
			(
				tags[1]->m_Text == "meta::property[.Serialize = true, .DebugName = \"x\"]" &&
				tags[1]->m_Line == 4,
				"bracket form keeps its inner ] and drops trailing spaces and \\r"
			);

			CHECK_FMT(!tags[0]->Is("meta::Struct{}"), "a tag never matches a word");
		}

		// The tokens after the tags are the same as with the flag off (the parsers see the same code).
		CHECK_FMT(on.m_Tokens.size() == off.m_Tokens.size() + tags.size(), "only TAG tokens are added");

		const metagen::LexResult open = metagen::Tokenize("int a;\n//[[meta::Property{ .Serialize = true }\n", false, true);

		CHECK_FMT(open.m_ErrorMessage != nullptr && open.m_ErrorLine == 2, "unclosed tag is an error on its line");

		// a declaration with an attribute that somebody commented out
		const metagen::LexResult plain = metagen::Tokenize("int a;\n", false);
		const metagen::LexResult foreign = metagen::Tokenize("//[[nodiscard]] int Count();\nint a;\n", false, true);

		CHECK_FMT
		(
			foreign.m_ErrorMessage == nullptr && foreign.m_Tokens.size() == plain.m_Tokens.size(),
			"an unclosed comment that is not ours is a plain comment"
		);
	}

	// Only R, u8R, uR, UR and LR open a raw string. An identifier that merely ends in R (VAR"x") is an identifier followed
	// by an ordinary string; it must not start a raw string (which would search the rest of the file for '(').
	void TestRawStringPrefixes()
	{
		const metagen::LexResult plain = metagen::Tokenize("int VAR\"x\"; int y;", false);
		CHECK_FMT
		(
			!plain.m_ErrorMessage,
			"VAR\"x\" lexes without error: %s",
			plain.m_ErrorMessage ? plain.m_ErrorMessage : "none"
		);

		CHECK_FMT
		(
			plain.m_Tokens.size() > 2 &&
			plain.m_Tokens[1].m_Type == metagen::TokenType::IDENTIFIER &&
			plain.m_Tokens[1].m_Text == "VAR" &&
			plain.m_Tokens[2].m_Type == metagen::TokenType::STRING &&
			plain.m_Tokens[2].m_Text == "\"x\"",
			"VAR is an identifier and \"x\" a string"
		);

		const char* const rawPrefixes[] = { "R", "u8R", "uR", "UR", "LR" };

		for (const char* prefix : rawPrefixes)
		{
			const std::string text = std::string("auto s = ") + prefix + "\"tag(a \"quoted\" )tag\";";
			const metagen::LexResult raw = metagen::Tokenize(text, false);
			bool isOneRawToken = false;

			for (const metagen::Token& token : raw.m_Tokens)
			{
				isOneRawToken = isOneRawToken ||
					(token.m_Type == metagen::TokenType::STRING &&
						token.m_Text == text.substr(9, text.size() - 10));
			}

			CHECK_FMT(!raw.m_ErrorMessage && isOneRawToken, "%s\"...\" is one raw string token", prefix);
		}
	}

	// The //[[meta::...]] tags end up as the same model as the macro tags, plus the type check for the generator.
	void TestCommentTagModel(const fs::path& dir)
	{
		const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(dir / "CommentTags.h"));

		CHECK_FMT
		(
			model.m_Diagnostics.empty(),
			"CommentTags.h: %s",
			model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str()
		);

		CHECK_FMT(model.m_Types.size() == 4, "types: %zu", model.m_Types.size());

		if (model.m_Types.size() != 4)
		{
			return;
		}

		const metagen::TypeDeclaration& channel = model.m_Types[0];
		CHECK_FMT(channel.m_RecordType == metagen::DeclarationType::ENUM &&
			channel.m_TagChecks.size() == 1, "enum tag");

		CHECK_FMT(channel.m_TagChecks[0].m_Type == "Enum" && channel.m_Enumerators.size() == 2, "enum check type");

		const metagen::TypeDeclaration& light = model.m_Types[1];
		CHECK_FMT(light.m_Namespace == "tagged" && light.m_Name == "Light", "struct name");
		CHECK_FMT(light.m_Attributes.size() == 2 && light.m_Attributes[1].m_Key == "DebugName", "struct designators");

		CHECK_FMT(light.m_Attributes[1].m_Value == "\"Light, with a comma\"", "a comma inside a string stays in the value");

		// m_UserData is skipped; the other seven members are reflected, in declaration order.
		CHECK_FMT(light.m_Fields.size() == 7, "fields: %zu", light.m_Fields.size());

		if (light.m_Fields.size() != 7)
		{
			return;
		}

		const metagen::FieldDeclaration& intensity = light.m_Fields[0];
		CHECK_FMT(intensity.m_Name == "m_Intensity" && intensity.m_Attributes.size() == 3, "one property per line adds up");

		CHECK_FMT(intensity.m_TagChecks.size() == 3 && intensity.m_TagChecks[2].m_Type == "Property", "one check per tag");

		CHECK_FMT(intensity.m_Attributes[1].m_Key == "Serialize" &&
			intensity.m_Attributes[1].m_Value == "true", "designator");

		CHECK_FMT(light.m_Fields[1].m_Attributes.size() == 3 && light.m_Fields[1].m_TagChecks.size() == 1, "combined tag");

		CHECK_FMT(light.m_Fields[2].m_Attributes.empty() && light.m_Fields[2].m_TagChecks.size() == 1, "bare tag");

		CHECK_FMT
		(
			light.m_Fields[3].m_Attributes.size() == 1 &&
			light.m_Fields[3].m_Attributes[0].m_Key == "transient",
			"Transient"
		);

		CHECK_FMT(light.m_Fields[4].m_Name == "m_Alias" && light.m_Fields[4].m_Type == "float", "Type designator");

		// Hlsl struct: Vec3 at 0, float packs into the row (12), Vec3 starts a new row (16), uint 28, Mat4 on a row (32): 96 bytes.
		const metagen::TypeDeclaration& constants = model.m_Types[2];
		CHECK_FMT(constants.m_Name == "Constants" && constants.m_HlslSize == 96, "hlsl size %u", constants.m_HlslSize);

		CHECK_FMT
		(
			constants.m_Fields.size() == 5 &&
			constants.m_Fields[1].m_HlslOffset == 12 &&
			constants.m_Fields[2].m_HlslOffset == 16,
			"hlsl packing"
		);

		CHECK_FMT
		(
			constants.m_Fields[3].m_HlslOffset == 28 && constants.m_Fields[4].m_HlslOffset == 32,
			"hlsl offsets after the vector"
		);

		CHECK_FMT
		(
			constants.m_Attributes.back().m_Key == "HlslSource" &&
			constants.m_Attributes.back().m_Value.find("float4x4 m_Transform;") != std::string::npos,
			"hlsl text"
		);

		CHECK_FMT
		(
			model.m_Types[3].m_Name == "MacroBeside" &&
			model.m_Types[3].m_Fields[0].m_Attributes[0].m_Key == "ui.drag",
			"macro form still works"
		);

		// The generated file includes the structs and checks every tag.
		metagen::EmitOptions options;
		options.m_IncludePath = "CommentTags.h";
		options.m_Stem = "comment_tags";
		const std::string generated = metagen::EmitFile(model, options);
		CHECK_FMT(generated.find("#include <Reflect/MetaTags.h>") != std::string::npos, "MetaTags.h included");

		CHECK_FMT(generated.find("meta::Property tag{};") != std::string::npos, "property check emitted");

		CHECK_FMT(generated.find("tag.DebugName = \"Test\";") != std::string::npos, "designator assigned");
	}

	// A comment of another tool between a tag and its declaration changes nothing.
	void TestForeignCommentAfterTag()
	{
		static constexpr const char* HEADER = R"(
//[[meta::struct]]
//[[ a note of another tool ]]
//[[ and one more ]]
struct First
{
	//[[meta::property[.Serialize = true]]]
	//[[ a note of another tool ]]
	int m_A;
};

//[[meta::enum]]
//[[ a note of another tool ]]
enum class Second { RED };
)";

		const metagen::FileModel model = metagen::ParseHeader(HEADER);

		CHECK_FMT
		(
			model.m_Diagnostics.empty(),
			"comment after a tag: %s",
			model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str()
		);

		CHECK_FMT(model.m_Types.size() == 2, "types after a tag and a comment: %zu", model.m_Types.size());
	}

	// Random inputs: must terminate quickly and never crash, whatever they contain.
	void TestFuzz(const fs::path& goldenDirectory)
	{
		std::mt19937 rng(12345);
		std::vector<std::string> seeds =
		{
			ReadFileContents(goldenDirectory / "Components.h"),
			ReadFileContents(goldenDirectory / "Nodes.meta"),
		};

		const char* const pieces[] =
		{
			"META_STRUCT(",
			"META_ENUM(",
			"META_PROPERTY(",
			"struct",
			"enum",
			"class",
			"{",
			"}",
			"(",
			")",
			"[",
			"]",
			";",
			",",
			"=",
			":",
			"::",
			"<",
			">",
			"m_X",
			"f32",
			"std::vector<",
			"\"",
			"'",
			"/*",
			"*/",
			"//",
			"\n",
			"#if",
			"@node",
			"template",
			"namespace",
			" ",
			"R\"(",
		};

		const auto start = std::chrono::steady_clock::now();
		// every parsed model, even an erroneous one, still emits its file header
		int emptyOutputs = 0;
		constexpr int ITERATIONS = 3000;

		for (int i = 0; i < ITERATIONS; ++i)
		{
			std::string text;

			if (i % 3 == 0)
			{
				const int count = static_cast<int>(rng() % 200);

				for (int k = 0; k < count; ++k)
				{
					text += pieces[rng() % (sizeof(pieces) / sizeof(pieces[0]))];
					text += ' ';
				}
			}
			else
			{
				text = seeds[static_cast<size_t>(i) % seeds.size()];
				const int mutations = 1 + static_cast<int>(rng() % 8);

				for (int k = 0; k < mutations && !text.empty(); ++k)
				{
					const size_t at = rng() % text.size();

					switch (rng() % 4)
					{
						case 0: text.erase(at, 1 + rng() % 16); break;
						case 1: text.insert(at, pieces[rng() % (sizeof(pieces) / sizeof(pieces[0]))]); break;
						case 2: text[at] = static_cast<char>(rng() % 256); break;
						default: text = text.substr(0, at); break;
					}
				}
			}

			for (bool table : { false, true })
			{
				const metagen::FileModel model = table ? metagen::ParseTable(text) : metagen::ParseHeader(text);

				metagen::EmitOptions options;
				options.m_Stem = "fuzz";
				options.m_Target = "fuzz";
				emptyOutputs += metagen::EmitFile(model, options).empty() ? 1 : 0;
			}
		}

		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		CHECK_FMT(seconds < 30.0, "fuzz took %.1f s", seconds);
		CHECK_FMT(emptyOutputs == 0, "%d fuzz inputs emitted nothing", emptyOutputs);
		std::printf("fuzz: %d inputs x 2 parsers in %.0f ms\n", ITERATIONS, seconds * 1000.0);
	}

	TEST_CASE("GeneratedDeclarationsKeepTheirNamesAndTypes")
	{
		std::mt19937 rng(54321);
		constexpr int ITERATIONS = 100;

		for (int i = 0; i < ITERATIONS; ++i)
		{
			const std::string name = "Generated" + std::to_string(i);
			const std::string field = "m_Field" + std::to_string(rng());
			const std::string type = rng() % 2 == 0 ? "f32" : "i32";
			const std::string text = "META_STRUCT()\nstruct " + name + " { " + type + " " + field + "; };\n";
			const metagen::FileModel model = metagen::ParseHeader(text);
			REQUIRE(model.m_Diagnostics.empty());
			REQUIRE(model.m_Types.size() == 1);
			CHECK(model.m_Types[0].m_Name == name);
			REQUIRE(model.m_Types[0].m_Fields.size() == 1);
			CHECK(model.m_Types[0].m_Fields[0].m_Name == field);
			CHECK(model.m_Types[0].m_Fields[0].m_Type == type);
		}
	}

	// Members Metagen cannot read are reported (Malformed/MacroPrefixMember.h, AnonymousUnionMember.h); skip is the user's
	// way to leave one out, and the members around them are still read.
	void TestUnreadableMembers()
	{
		const std::vector<std::string> skippedLines =
		{
			"META_STRUCT()",
			"struct A",
			"{",
			"    META_PROPERTY(skip)",
			"    union { f32 m_X; u32 m_Bits; };",
			"    META_PROPERTY(skip)",
			"    GPU_ALIGN(16) f32 m_Tint;",
			"    alignas(16) f32 m_Aligned = 0.0f;",
			"    f32 Length() const;",
			"    f32 m_After = 1.0f;",
			"};",
		};

		const metagen::FileModel skipped = metagen::ParseHeader(JoinLines(skippedLines));

		CHECK_FMT
		(
			skipped.m_Diagnostics.empty(),
			"skip leaves a member out silently: %zu diagnostics, first: %s",
			skipped.m_Diagnostics.size(),
			skipped.m_Diagnostics.empty() ? "none" : skipped.m_Diagnostics[0].m_Message.c_str()
		);

		CHECK_FMT
		(
			skipped.m_Types.size() == 1 &&
			skipped.m_Types[0].m_Fields.size() == 2 &&
			skipped.m_Types[0].m_Fields[0].m_Name == "m_Aligned" &&
			skipped.m_Types[0].m_Fields[1].m_Name == "m_After",
			"the other members are read"
		);

		const std::vector<std::string> unreadableLines =
		{
			"META_STRUCT()",
			"struct B",
			"{",
			"    GPU_ALIGN(16) f32 m_Tint;",
			"    f32 m_After = 1.0f;",
			"};",
		};

		const metagen::FileModel unreadable = metagen::ParseHeader(JoinLines(unreadableLines));

		CHECK_FMT(unreadable.m_Diagnostics.size() == 1, "one error for the macro member: %zu", unreadable.m_Diagnostics.size());

		// Pointer and reference members behind a macro, and an anonymous union with its own attributes, are reported one by one.
		const std::vector<std::string> shapesLines =
		{
			"META_STRUCT()",
			"struct C",
			"{",
			"    GPU_ALIGN(16) f32* m_Pointer = nullptr;",
			"    GPU_ALIGN(16) Vec4& m_Reference;",
			"    GPU_ALIGN(16) Vec4&& m_Moved;",
			"    union alignas(16) { f32 m_Z; };",
			"    f32 m_After = 1.0f;",
			"};",
		};

		const metagen::FileModel shapes = metagen::ParseHeader(JoinLines(shapesLines));

		CHECK_FMT(shapes.m_Diagnostics.size() == 4, "four errors: %zu", shapes.m_Diagnostics.size());
	}

	// A member with a thread-safety annotation behind its name is still read as a member. A function with an export macro has
	// the same shape and is not a member.
	void TestAnnotatedMembers()
	{
		const std::vector<std::string> lines =
		{
			"META_STRUCT()",
			"struct A",
			"{",
			"    f32 m_Plain CORE_GUARDED_BY(m_Mutex);",
			"    f32 m_WithValue CORE_GUARDED_BY(m_Pool.m_Mutexes[0]) = 1.0f;",
			"    f32 m_Weights[4] GUARDED_BY(Lock(this)) = {};",
			"    API f32 Length(int count);",
			"    f32 Locked(int count) CORE_REQUIRES(m_Mutex);",
			"    f32 Unlocked(int count) const;",
			"    f32 m_After = 1.0f;",
			"};",
		};

		const metagen::FileModel model = metagen::ParseHeader(JoinLines(lines));

		CHECK_FMT
		(
			model.m_Diagnostics.empty(),
			"every line is read: %zu diagnostics, first: %s",
			model.m_Diagnostics.size(),
			model.m_Diagnostics.empty() ? "none" : model.m_Diagnostics[0].m_Message.c_str()
		);

		REQUIRE(model.m_Types.size() == 1);
		const std::vector<metagen::FieldDeclaration>& fields = model.m_Types[0].m_Fields;

		REQUIRE(fields.size() == 4);
		CHECK(fields[0].m_Name == "m_Plain");
		CHECK(fields[1].m_Name == "m_WithValue");
		CHECK(fields[2].m_Name == "m_Weights");
		CHECK(fields[2].m_ContainerType == metagen::ContainerType::ARRAY);
		CHECK(fields[2].m_CountExpression == "4");
		CHECK(fields[3].m_Name == "m_After");

		for (const metagen::FieldDeclaration& field : fields)
		{
			CHECK(field.m_Type == "f32");
		}

		// what cannot be reflected is an error with the annotation as without it
		const std::vector<std::string> pointerLines =
		{
			"META_STRUCT()",
			"struct B",
			"{",
			"    f32* m_Ring PT_GUARDED_BY(m_Mutex) = nullptr;",
			"};",
		};

		const metagen::FileModel pointer = metagen::ParseHeader(JoinLines(pointerLines));

		CHECK_FMT(pointer.m_Diagnostics.size() == 1, "one error for the pointer: %zu", pointer.m_Diagnostics.size());

		// an annotation in front of everything else, and the word alone as the name of a member
		const std::vector<std::string> edgeLines =
		{
			"GUARDED_BY(m_Mutex)",
			"META_STRUCT()",
			"struct C",
			"{",
			"    f32 GUARDED_BY;",
			"    f32 m_After = 1.0f;",
			"};",
		};

		const metagen::FileModel edge = metagen::ParseHeader(JoinLines(edgeLines));

		REQUIRE(edge.m_Types.size() == 1);
		REQUIRE(edge.m_Types[0].m_Fields.size() == 2);
		CHECK(edge.m_Types[0].m_Fields[0].m_Name == "GUARDED_BY");
		CHECK(edge.m_Types[0].m_Fields[1].m_Name == "m_After");

		// an annotation without its closing bracket gives as many types and errors as any other macro without one
		const std::vector<std::string> openLines =
		{
			"META_STRUCT()",
			"struct D",
			"{",
			"    f32 m_Open GUARDED_BY(m_Mutex;",
			"    f32 m_After = 1.0f;",
			"};",
		};

		std::vector<std::string> unknownMacroLines = openLines;
		unknownMacroLines[3] = "    f32 m_Open OTHER_MACRO(m_Mutex;";

		const metagen::FileModel open = metagen::ParseHeader(JoinLines(openLines));
		const metagen::FileModel unknownMacro = metagen::ParseHeader(JoinLines(unknownMacroLines));

		CHECK(open.m_Types.size() == unknownMacro.m_Types.size());
		CHECK(open.m_Diagnostics.size() == unknownMacro.m_Diagnostics.size());
	}

	// `struct Vec3 m_A{}` declares a member as `Vec3 m_A{}` does; types defined inside the struct are not members.
	void TestMembersWithTypeKeyword()
	{
		const std::vector<std::string> lines =
		{
			"META_STRUCT()",
			"struct A",
			"{",
			"    struct Vec3 m_Position{};",
			"    struct math::Vec3 m_Scale = {};",
			"    enum Mode m_Mode{ Mode::FAST };",
			"    struct Inner { f32 m_X; };",
			"    struct API Exported { f32 m_Y; };",
			"    struct Derived final : public Inner { f32 m_Z; };",
			"    enum class Side : u8 { LEFT, RIGHT };",
			"    f32 m_After = 1.0f;",
			"};",
		};

		const metagen::FileModel model = metagen::ParseHeader(JoinLines(lines));

		CHECK_FMT
		(
			model.m_Diagnostics.empty(),
			"every line is read: %zu diagnostics, first: %s",
			model.m_Diagnostics.size(),
			model.m_Diagnostics.empty() ? "none" : model.m_Diagnostics[0].m_Message.c_str()
		);

		REQUIRE(model.m_Types.size() == 1);
		std::string names;

		for (const auto& field : model.m_Types[0].m_Fields)
		{
			names += field.m_Name + " ";
		}

		CHECK_FMT(names == "m_Position m_Scale m_Mode m_After ", "the members: %s", names.c_str());

		// A template metagen does not know is an error, with the keyword and without it.
		for (const char* member : { "    struct List<int> m_Items{ 1, 2 };", "    List<int> m_Items{ 1, 2 };" })
		{
			const metagen::FileModel refused =
				metagen::ParseHeader(JoinLines({ "META_STRUCT()", "struct A", "{", member, "};" }));

			REQUIRE(refused.m_Diagnostics.size() == 1);
			const std::string& message = refused.m_Diagnostics[0].m_Message;
			CHECK_FMT(message.starts_with("template type 'List<int>' in A::m_Items"), "%s: %s", member, message.c_str());
		}
	}

	// A UTF-8 byte order mark, as some editors and PowerShell write it, is no part of the text.
	void TestByteOrderMark()
	{
		const std::string mark = "\xEF\xBB\xBF";
		const metagen::FileModel header = metagen::ParseHeader(mark + "//[[meta::struct]]\nstruct A { int m_A; };\n");
		CHECK_FMT(header.m_Diagnostics.empty(), "a header: %zu diagnostics", header.m_Diagnostics.size());
		CHECK_FMT(header.m_Types.size() == 1, "its first tag counts: %zu types", header.m_Types.size());

		const std::string tableText = mark + "@node A { }"; // the tokens point into it
		const metagen::LexResult table = metagen::Tokenize(tableText, true);
		REQUIRE(!table.m_Tokens.empty());
		CHECK_FMT(table.m_Tokens[0].Is('@'), "a table starts with its first record");
	}

	// A text attribute is stored as the compiler would read it: literals side by side are one text, `\"` is a quote.
	void TestTextAttributes()
	{
		const std::vector<std::string> lines =
		{
			"META_STRUCT()",
			"struct A",
			"{",
			"    META_PROPERTY(tooltip = \"one, \" \"two\")",
			"    f32 m_Split = 1.0f;",
			"    META_PROPERTY(tooltip = \"the \\\"red\\\" one\")",
			"    f32 m_Quoted = 1.0f;",
			"    META_PROPERTY(tooltip = \"\", min = -1.0f)",
			"    f32 m_Empty = 1.0f;",
			"};",
		};

		const metagen::FileModel model = metagen::ParseHeader(JoinLines(lines));
		metagen::EmitOptions options;
		options.m_Target = "test";
		options.m_Stem = "text";
		const std::string out = metagen::EmitFile(model, options);

		CHECK_FMT(model.m_Diagnostics.empty(), "%zu diagnostics", model.m_Diagnostics.size());
		CHECK_FMT
		(
			out.find("{ \"tooltip\", \"one, two\" }") != std::string::npos,
			"two literals are one text:\n%s",
			out.c_str()
		);

		CHECK_FMT
		(
			out.find("{ \"tooltip\", \"the \\\"red\\\" one\" }") != std::string::npos,
			"a quote is a quote:\n%s",
			out.c_str()
		);

		CHECK_FMT
		(
			out.find("{ \"tooltip\", \"\" }, { \"min\", \"-1.0f\" }") != std::string::npos,
			"an empty text:\n%s",
			out.c_str()
		);
	}

	// Writes that fail are reported: a depfile or stamp that cannot be written fails the run (a stale depfile hides a new header
	// from the build system), a cache that cannot be written only warns. A folder where the file should be makes the write fail.
	void TestWriteFailures(const fs::path& goldenDirectory)
	{
		const fs::path root = fs::temp_directory_path() /
			("metagen_writefail_" +
				std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

		const fs::path src = root / "src";
		fs::create_directories(src);
		fs::copy_file(goldenDirectory / "Empty.h", src / "Empty.h");

		auto optionsFor = [&](const char* name)
		{
			metagen::RunOptions options;
			options.m_Inputs = { (src / "Empty.h").string() };
			options.m_OutputDirectory = (root / name).string();
			options.m_Target = name;
			options.m_IncludeRoot = src.string();

			return options;
		};

		metagen::RunOptions clean = optionsFor("clean");
		clean.m_Stamp = (root / "clean" / "clean.stamp").string();
		clean.m_Depfile = (root / "clean" / "clean.d").string();
		metagen::RunStats cleanStats;
		CHECK_FMT(metagen::Run(clean, cleanStats) == 0, "the same run writes everything");

		metagen::RunOptions depfile = optionsFor("depfile");
		depfile.m_Depfile = (root / "depfile" / "depfile.d").string();
		fs::create_directories(depfile.m_Depfile);
		metagen::RunStats depfileStats;
		CHECK_FMT(metagen::Run(depfile, depfileStats) == 2, "a depfile that cannot be written fails the run");

		metagen::RunOptions stamp = optionsFor("stamp");
		stamp.m_Stamp = (root / "stamp" / "stamp.stamp").string();
		fs::create_directories(stamp.m_Stamp);
		metagen::RunStats stampStats;
		CHECK_FMT(metagen::Run(stamp, stampStats) == 2, "a stamp that cannot be written fails the run");

		metagen::RunOptions cache = optionsFor("cache");
		fs::create_directories(root / "cache" / "cache.metagen-cache");
		metagen::RunStats cacheStats;
		CHECK_FMT(metagen::Run(cache, cacheStats) == 0, "a cache that cannot be written only warns");

		std::error_code ec;
		fs::remove_all(root, ec);
	}

	void TestDriver(const fs::path& goldenDirectory)
	{
		const fs::path root = fs::temp_directory_path() /
			("metagen_tests_" +
				std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

		const fs::path src = root / "src";
		const fs::path out = root / "out";
		fs::create_directories(src);
		fs::copy_file(goldenDirectory / "Components.h", src / "Components.h");
		fs::copy_file(goldenDirectory / "Nodes.meta", src / "Nodes.meta");
		fs::copy_file(goldenDirectory / "Empty.h", src / "Empty.h");

		metagen::RunOptions options;
		options.m_Inputs =
		{
			(src / "Components.h").string(),
			(src / "Nodes.meta").string(),
			(src / "Empty.h").string(),
		};

		options.m_OutputDirectory = out.string();
		options.m_Target = "drv";
		options.m_IncludeRoot = src.string();
		options.m_Stamp = (out / "drv.stamp").string();
		options.m_Depfile = (out / "drv.d").string();

		metagen::RunStats cold;
		CHECK_FMT(metagen::Run(options, cold) == 0, "cold run failed");
		CHECK_FMT
		(
			cold.m_ParsedCount == 3 && cold.m_WrittenCount == 4,
			"cold: parsed %u written %u",
			cold.m_ParsedCount,
			cold.m_WrittenCount
		);

		CHECK_FMT
		(
			fs::exists(out / "Components.meta.cpp") &&
			fs::exists(out / "drv.registry.meta.cpp") &&
			fs::exists(out / "drv.stamp"),
			"outputs"
		);

		const std::string generated = ReadFileContents(out / "Components.meta.cpp");
		CHECK_FMT(generated.find("#include \"Components.h\"") != std::string::npos, "include relative to the include root");

		CHECK_FMT(ReadFileContents(out / "drv.d").find("Components.h") != std::string::npos, "depfile lists inputs");

		metagen::RunStats warm;
		CHECK_FMT(metagen::Run(options, warm) == 0, "warm run failed");
		CHECK_FMT
		(
			warm.m_CacheHits == 3 && warm.m_ParsedCount == 0 && warm.m_WrittenCount == 0,
			"warm: hits %u parsed %u written %u",
			warm.m_CacheHits,
			warm.m_ParsedCount,
			warm.m_WrittenCount
		);

		// Touch without change: the content hash still hits; nothing written.
		fs::last_write_time(src / "Components.h", fs::last_write_time(src / "Components.h") + std::chrono::seconds(5));

		metagen::RunStats touched;
		CHECK_FMT
		(
			metagen::Run(options, touched) == 0 &&
			touched.m_ParsedCount == 0 &&
			touched.m_WrittenCount == 0 &&
			touched.m_CacheHits == 3,
			"touched: parsed %u written %u",
			touched.m_ParsedCount,
			touched.m_WrittenCount
		);

		// A comment change: the file is parsed again, but the output bytes are equal, so nothing is written.
		std::string text = ReadFileContents(src / "Empty.h");
		WriteFileContents(src / "Empty.h", text + "// trailing comment\n");
		metagen::RunStats edited;
		CHECK_FMT
		(
			metagen::Run(options, edited) == 0 && edited.m_ParsedCount == 1 && edited.m_WrittenCount == 0,
			"edit: parsed %u written %u",
			edited.m_ParsedCount,
			edited.m_WrittenCount
		);

		// A real change: exactly that output is rewritten; the registry stays (same file list).
		text = ReadFileContents(src / "Components.h");
		const size_t at = text.find("f32 z = 0.0f;");
		text.insert(at, "f32 w = 0.0f;\n    ");
		WriteFileContents(src / "Components.h", text);
		CHECK_FMT
		(
			metagen::Run(options, edited) == 0 && edited.m_WrittenCount == 1,
			"change: written %u",
			edited.m_WrittenCount
		);

		CHECK_FMT(ReadFileContents(out / "Components.meta.cpp").find("w") != std::string::npos, "new field generated");

		// --check: nothing stale now; then stale after another change, and nothing written by the check.
		metagen::RunOptions check = options;
		check.m_IsCheckOnly = true;
		metagen::RunStats checked;
		CHECK_FMT(metagen::Run(check, checked) == 0, "check on fresh outputs");
		WriteFileContents(src / "Components.h", text + "META_ENUM()\nenum class Late : u8 { A, };\n");

		CHECK_FMT(metagen::Run(check, checked) == 1, "check on stale outputs");
		CHECK_FMT(ReadFileContents(out / "Components.meta.cpp").find("Late") == std::string::npos, "check wrote nothing");

		// Errors: exit code 2, message with file and line, stamp not touched.
		WriteFileContents(src / "Components.h", "META_STRUCT()\nstruct Bad { int* m_P; };\n");
		fs::remove(out / "drv.stamp");
		metagen::RunStats failed;
		CHECK_FMT(metagen::Run(options, failed) == 2 && failed.m_Errors == 1, "error run");
		CHECK_FMT(!fs::exists(out / "drv.stamp"), "stamp untouched on error");

		// Adding a file rewrites the registry.
		WriteFileContents(src / "Components.h", "META_STRUCT()\nstruct Fine { int m_P; };\n");
		WriteFileContents(src / "extra.h", "#pragma once\n");
		options.m_Inputs.push_back((src / "extra.h").string());
		metagen::RunStats added;
		CHECK_FMT(metagen::Run(options, added) == 0, "add run");
		CHECK_FMT
		(
			ReadFileContents(out / "drv.registry.meta.cpp").find("MetaRegisterFile_drv_extra") != std::string::npos,
			"registry lists the new file"
		);

		// Two inputs with the same stem: both use their include path as the output name.
		fs::create_directories(src / "other");
		WriteFileContents(src / "other" / "extra.h", "#pragma once\n");
		options.m_Inputs.push_back((src / "other" / "extra.h").string());
		metagen::RunStats dup;
		CHECK_FMT(metagen::Run(options, dup) == 0, "same stems in two folders");
		CHECK_FMT(fs::exists(out / "extra.meta.cpp") && fs::exists(out / "other_extra.meta.cpp"), "include-path output names");

		CHECK_FMT
		(
			ReadFileContents(out / "drv.registry.meta.cpp").find("MetaRegisterFile_drv_other_extra") != std::string::npos,
			"registry uses them"
		);

		// The same input twice: a clear error.
		options.m_Inputs.push_back((src / "other" / "extra.h").string());
		CHECK_FMT(metagen::Run(options, dup) == 2, "an input listed twice must fail");

		// A deleted output is regenerated although the cache says the input did not change.
		options.m_Inputs.pop_back();
		fs::remove(out / "Components.meta.cpp");
		metagen::RunStats regenerated;
		CHECK_FMT
		(
			metagen::Run(options, regenerated) == 0 && fs::exists(out / "Components.meta.cpp"),
			"deleted output regenerated"
		);

		// Two headers of one target declaring the same qualified name: an error naming both places, also when the second
		// run takes both files from the cache (the names are cached with the entries).
		WriteFileContents(src / "other" / "extra.h", "META_STRUCT()\nstruct Fine { int m_Q; };\n");
		metagen::RunStats sameName;
		CHECK_FMT(metagen::Run(options, sameName) == 2 && sameName.m_Errors >= 1, "two types with one name: error run");

		metagen::RunStats sameNameCached;
		CHECK_FMT(metagen::Run(options, sameNameCached) == 2, "the duplicate is found from the cache too");

		WriteFileContents(src / "other" / "extra.h", "META_STRUCT()\nstruct Other { int m_Q; };\n");
		metagen::RunStats sameNameFixed;
		CHECK_FMT(metagen::Run(options, sameNameFixed) == 0, "renamed: the run succeeds");

		// --check compares the outputs themselves: one that was edited by hand is stale although its input did not change.
		metagen::RunOptions checkEdited = options;
		checkEdited.m_IsCheckOnly = true;
		metagen::RunStats beforeEdit; // Run adds to the counts it is given
		CHECK_FMT(metagen::Run(checkEdited, beforeEdit) == 0, "check before the edit");
		const std::string untouched = ReadFileContents(out / "Components.meta.cpp");
		WriteFileContents(out / "Components.meta.cpp", untouched + "// edited by hand\n");
		metagen::RunStats afterEdit;
		CHECK_FMT(metagen::Run(checkEdited, afterEdit) == 1, "check on an edited output");
		WriteFileContents(out / "Components.meta.cpp", untouched);

		// When the second header with the same stem is removed, the first gets its short output name back. The file of that
		// name on disk is out of date and must be written again.
		fs::create_directories(src / "one");
		fs::create_directories(src / "two");
		WriteFileContents(src / "one" / "pair.h", "META_STRUCT()\nstruct First { int m_Old; };\n");
		WriteFileContents(src / "two" / "pair.h", "#pragma once\n");
		options.m_Inputs.push_back((src / "one" / "pair.h").string());
		CHECK_FMT(metagen::Run(options, sameNameFixed) == 0 && fs::exists(out / "pair.meta.cpp"), "a stem alone is short");
		options.m_Inputs.push_back((src / "two" / "pair.h").string());
		WriteFileContents(src / "one" / "pair.h", "META_STRUCT()\nstruct First { int m_AddedLater; };\n");
		CHECK_FMT
		(
			metagen::Run(options, sameNameFixed) == 0 && fs::exists(out / "one_pair.meta.cpp"),
			"a change under the long name"
		);

		options.m_Inputs.pop_back();
		CHECK_FMT(metagen::Run(options, sameNameFixed) == 0, "one header of the stem again");
		CHECK_FMT
		(
			ReadFileContents(out / "pair.meta.cpp").find("m_AddedLater") != std::string::npos,
			"the output of the short name is written again"
		);

		std::error_code ec;
		fs::remove_all(root, ec);
	}

	// The names of the outputs: --list-outputs prints what a run would write, and --expect-output (what Cmake/Metagen.cmake passes)
	// turns a disagreement about a name into an error before anything is written. Two headers with one stem take their include path.
	void TestOutputNames()
	{
		const fs::path root = fs::temp_directory_path() /
			("metagen_names_" +
				std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

		const fs::path src = root / "src";
		const fs::path out = root / "out";
		fs::create_directories(src / "core");
		fs::create_directories(src / "graph");
		WriteFileContents(src / "core" / "Types.h", "#pragma once\n");
		WriteFileContents(src / "graph" / "Types.h", "#pragma once\n");
		WriteFileContents(src / "Solo.h", "#pragma once\n");

		metagen::RunOptions options;
		options.m_Inputs =
		{
			(src / "core" / "Types.h").string(),
			(src / "graph" / "Types.h").string(),
			(src / "Solo.h").string(),
		};

		options.m_OutputDirectory = out.string();
		options.m_Target = "names";
		options.m_IncludeRoot = src.string();

		std::FILE* listing = std::tmpfile();
		CHECK_FMT(listing != nullptr, "tmpfile");
		CHECK_FMT(metagen::ListOutputs(options, listing) == 0, "list-outputs");
		std::rewind(listing);
		std::string text;
		char buffer[512];

		while (std::fgets(buffer, sizeof(buffer), listing) != nullptr)
		{
			text += buffer;
		}

		std::fclose(listing);
		const std::string outText = fs::path(out).lexically_normal().generic_string();

		for (const char* name : { "core_Types.meta.cpp", "graph_Types.meta.cpp", "Solo.meta.cpp" })
		{
			CHECK_FMT
			(
				text.find(outText + "/" + name + "\n") != std::string::npos,
				"the listing names %s:\n%s",
				name,
				text.c_str()
			);
		}

		CHECK_FMT(!fs::exists(out), "listing the outputs creates nothing");

		// The names the build system declared agree: the run goes on. A wrong one (the plain stem for a colliding stem) is an error
		// that names the input, and nothing is written.
		options.m_ExpectedOutputs =
		{
			{ (src / "core" / "Types.h").string(), (out / "core_Types.meta.cpp").string() },
		};

		metagen::RunStats agreed;
		CHECK_FMT(metagen::Run(options, agreed) == 0 && fs::exists(out / "core_Types.meta.cpp"), "agreeing names");

		options.m_ExpectedOutputs =
		{
			{ (src / "graph" / "Types.h").string(), (out / "Types.meta.cpp").string() },
		};

		options.m_OutputDirectory = (root / "out_wrong").string();
		metagen::RunStats disagreed;
		CHECK_FMT
		(
			metagen::Run(options, disagreed) == 2 &&
			!fs::exists(root / "out_wrong" / "graph_Types.meta.cpp"),
			"wrong name"
		);

		std::error_code ec;
		fs::remove_all(root, ec);
	}

} // namespace

// The compiled-in tests folder and the golden update switch.
fs::path TestsDirectory()
{
	return fs::path(METAGEN_TESTS_DIR);
}

bool ShouldUpdateGolden()
{
	const char* value = std::getenv("METAGEN_UPDATE_GOLDEN");

	return value != nullptr && std::strcmp(value, "1") == 0;
}

TEST_CASE("SharedScanRules")
{
	TestSharedScanRules();
}

TEST_CASE("Scanner")
{
	TestScanner();
}

TEST_CASE("CommentTagLexer")
{
	TestCommentTagLexer();
}

TEST_CASE("RawStringPrefixes")
{
	TestRawStringPrefixes();
}

TEST_CASE("Golden")
{
	TestGolden(TestsDirectory() / "Golden", ShouldUpdateGolden());
}

TEST_CASE("GoldenModel")
{
	TestGoldenModel(TestsDirectory() / "Golden");
}

TEST_CASE("CommentTagModel")
{
	TestCommentTagModel(TestsDirectory() / "Golden");
}

TEST_CASE("ForeignCommentAfterTag")
{
	TestForeignCommentAfterTag();
}

TEST_CASE("Malformed")
{
	TestMalformed(TestsDirectory() / "Malformed");
}

TEST_CASE("Fuzz")
{
	TestFuzz(TestsDirectory() / "Golden");
}

TEST_CASE("Driver")
{
	TestDriver(TestsDirectory() / "Golden");
}

TEST_CASE("OutputNames")
{
	TestOutputNames();
}

TEST_CASE("UnreadableMembers")
{
	TestUnreadableMembers();
}

TEST_CASE("AnnotatedMembers")
{
	TestAnnotatedMembers();
}

TEST_CASE("MembersWithTypeKeyword")
{
	TestMembersWithTypeKeyword();
}

TEST_CASE("ByteOrderMark")
{
	TestByteOrderMark();
}

TEST_CASE("TextAttributes")
{
	TestTextAttributes();
}

TEST_CASE("WriteFailures")
{
	TestWriteFailures(TestsDirectory() / "Golden");
}
