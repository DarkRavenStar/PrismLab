// Tools/Lint/Tests/LintTests.cpp
// LintTests: the judgements of PrismLabLint (doctest). SIMD byte scans against the scalar reference, the strict TOML reader
// and the LintRules.toml schema, every rule on the cases Tools/Lint.py --selftest pins (and the edge cases the C++ port must
// read the same way), and whole runs over synthetic trees.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"

#include "AnonymousNamespaces.h"
#include "CppHeads.h"
#include "CppRules.h"
#include "CppText.h"
#include "LintCache.h"
#include "LintConfig.h"
#include "LintEngine.h"
#include "SIMDScan.h"
#include "TOMLLite.h"
#include "ToolTypes.h"

namespace fs = std::filesystem;

namespace
{
	constexpr int RANDOM_SEED = 20261214;
	// buffer sizes 0..300 cover several 16 and 32-byte blocks and every tail
	constexpr std::size_t PARITY_SIZE_MAX = 300;
	constexpr int PARITY_ROUNDS = 4;

	prismlint::SourceFile Prepare(std::string_view text)
	{
		prismlint::SourceFile file;
		file.m_Text = prismlint::NormalizeSource(text);
		prismlint::PrepareSource(file, true);

		return file;
	}

	std::vector<std::string> FunctionNames(std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);
		std::vector<prismlint::FunctionDefinition> definitions;
		std::vector<prismlint::FunctionDeclaration> declarations;
		prismlint::ScanFunctions(file, definitions, declarations);
		std::vector<std::string> names;

		for (const prismlint::FunctionDefinition& function : definitions)
		{
			names.push_back(function.m_Name);
		}

		return names;
	}

	std::vector<int> FunctionLengths(std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);
		std::vector<prismlint::FunctionDefinition> definitions;
		std::vector<prismlint::FunctionDeclaration> declarations;
		prismlint::ScanFunctions(file, definitions, declarations);
		std::vector<int> lengths;

		for (const prismlint::FunctionDefinition& function : definitions)
		{
			lengths.push_back(static_cast<int>(file.LineOf(function.m_Close) - file.LineOf(function.m_Open) + 1));
		}

		return lengths;
	}

	std::vector<std::string> LocalTypes(std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);
		std::vector<prismlint::FunctionDefinition> definitions;
		std::vector<prismlint::FunctionDeclaration> declarations;
		prismlint::ScanFunctions(file, definitions, declarations);
		std::vector<std::string> names;

		for (const prismlint::FunctionDefinition& function : definitions)
		{
			for (std::string& name : prismlint::LocalTypeNames(file, function))
			{
				names.push_back(std::move(name));
			}
		}

		return names;
	}

	// (depth, line offset) of the one function F wrapping `statements`.
	std::pair<u32, u32> NestingOf(const std::string& statements)
	{
		const prismlint::SourceFile file = Prepare("void F()\n{\n" + statements + "\n}\n");
		std::vector<prismlint::FunctionDefinition> definitions;
		std::vector<prismlint::FunctionDeclaration> declarations;
		prismlint::ScanFunctions(file, definitions, declarations);
		REQUIRE(definitions.size() == 1);
		const prismlint::Nesting nesting = prismlint::ControlNesting(file, definitions[0]);

		return { nesting.m_Depth, nesting.m_LineOffset };
	}

	// (depth, line offset) of the first function of `text`, which may define more functions.
	std::pair<u32, u32> NestingOfFirst(std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);
		std::vector<prismlint::FunctionDefinition> definitions;
		std::vector<prismlint::FunctionDeclaration> declarations;
		prismlint::ScanFunctions(file, definitions, declarations);
		REQUIRE(!definitions.empty());
		const prismlint::Nesting nesting = prismlint::ControlNesting(file, definitions[0]);

		return { nesting.m_Depth, nesting.m_LineOffset };
	}

	const std::vector<std::string> SELFTEST_PREFERRED = { "UI", "IBL", "IR", "ID",
		"GPU", "LOD", "JSON", "PNG", "SDL", "MSDF" };

	// (kind, name) of the acronym findings of a file's declarations (the file name is checked by the engine).
	std::vector<std::pair<std::string, std::string>> AcronymNames(std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);
		std::vector<std::pair<std::string, std::string>> found;

		for (const prismlint::NamedDeclaration& named : prismlint::FindTypeDeclarations(file))
		{
			if (!prismlint::AcronymProblem(named.m_Name, SELFTEST_PREFERRED).empty())
			{
				found.emplace_back("type", named.m_Name);
			}
		}

		std::vector<prismlint::FunctionDefinition> definitions;
		std::vector<prismlint::FunctionDeclaration> declarations;
		prismlint::ScanFunctions(file, definitions, declarations);
		std::vector<std::pair<u32, std::string>> functions;

		for (const prismlint::FunctionDefinition& function : definitions)
		{
			functions.emplace_back(file.LineOf(function.m_Open), function.m_Name);
		}

		for (const prismlint::FunctionDeclaration& declaration : declarations)
		{
			functions.emplace_back(declaration.m_Line, declaration.m_Name);
		}

		std::stable_sort
		(
			functions.begin(),
			functions.end(),
			[](const auto& a, const auto& b) { return a.first < b.first; }
		);

		for (const auto& [line, qualified] : functions)
		{
			const std::size_t separator = qualified.rfind("::");
			const std::string last = separator == std::string::npos ? qualified : qualified.substr(separator + 2);

			if (!prismlint::AcronymProblem(last, SELFTEST_PREFERRED).empty())
			{
				found.emplace_back("function", last);
			}
		}

		return found;
	}

	std::vector<std::string> ContainerLines(std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);
		std::vector<std::string> lines;

		for (const prismlint::ContainerUse& use : prismlint::FindContainerUses
			 (
				 file,
				 { "map",
			"set",
			"function",
			"mutex",
			"unordered_map",
			"shared_timed_mutex",
			"recursive_timed_mutex" }
			 ))
		{
			lines.push_back(std::to_string(use.m_Line) + ":" + use.m_Name);
		}

		return lines;
	}

	// The schema problem of a TOML text ("" when valid).
	std::string Problem(std::string_view text, const fs::path& root = {}, bool requiresEveryTable = false)
	{
		prismlint::TOMLValue document;
		std::string error;

		if (!prismlint::ParseTOML(text, document, error))
		{
			return "parse: " + error;
		}

		return prismlint::ValidateRules(document, root, requiresEveryTable);
	}

	bool Has(std::string_view text, std::string_view part)
	{
		return text.find(part) != std::string_view::npos;
	}

	// A fresh folder below the temp folder, removed when the test ends.
	struct TempTree
	{
		fs::path m_Root;

		TempTree()
		{
			std::random_device device;
			m_Root = fs::temp_directory_path() / ("prismlab_lint_test_" + std::to_string(device()));
			fs::create_directories(m_Root);
		}

		~TempTree()
		{
			std::error_code code;
			fs::remove_all(m_Root, code);
		}

		void Write(const std::string& relative, std::string_view text) const
		{
			const fs::path path = m_Root / relative;
			fs::create_directories(path.parent_path());
			std::ofstream(path, std::ios::binary) << text;
		}
	};

	// the rules of the tree tests (as SELFTEST_RULES of Tools/Lint.py, without nested_anonymous_namespaces) live in
	// Tools/Lint/Tests/Data/TreeRules.toml; a missing file stops the run with its path instead of failing every test oddly.
	std::string LoadTreeRules()
	{
		const fs::path path = fs::path(PRISMLINT_REPOSITORY_ROOT) / "Tools/Lint/Tests/Data/TreeRules.toml";
		std::ifstream in(path, std::ios::binary);
		std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

		if (text.empty())
		{
			std::fprintf(stderr, "LintTests: cannot read %s\n", path.string().c_str());
			std::abort();
		}

		return text;
	}

	const std::string TREE_RULES = LoadTreeRules();

	bool RunTree(
		const TempTree& tree,
		std::string_view rules,
		const std::vector<std::string>& only,
		prismlint::RunReport& report,
		std::string& error
	)
	{
		prismlint::TOMLValue document;

		if (!prismlint::ParseTOML(rules, document, error))
		{
			return false;
		}

		error = prismlint::ValidateRules(document, tree.m_Root, false);

		if (!error.empty())
		{
			return false;
		}

		prismlint::RunOptions options;
		options.m_Root = tree.m_Root;
		options.m_Only = only;

		return prismlint::RunLint(prismlint::BuildConfig(document), options, report, error);
	}
} // namespace

TEST_CASE("simd byte scans match the scalar reference")
{
	std::mt19937 random(RANDOM_SEED);
	const simdscan::ByteSet sets[] =
	{
		simdscan::ByteSet("\n"),
		simdscan::ByteSet("{}();"),
		simdscan::ByteSet("/\"'"),
		simdscan::ByteSet("escu"),
		simdscan::ByteSet("\x80\xff\x01"),
	};

	const std::string alphabet = std::string("{}();/\"'escu\n \t\x80\xff\x01") + "abcXYZ019";

	for (int round = 0; round < PARITY_ROUNDS; ++round)
	{
		for (std::size_t size = 0; size <= PARITY_SIZE_MAX; ++size)
		{
			std::string text(size, ' ');

			for (char& c : text)
			{
				c = alphabet[random() % alphabet.size()];
			}

			for (const simdscan::ByteSet& set : sets)
			{
				std::vector<u32> scalar;
				std::vector<u32> vector;
				simdscan::scalar::CollectPositions(text.data(), text.size(), set, scalar);
				simdscan::CollectPositions(text, set, vector);
				REQUIRE(scalar == vector);
				REQUIRE(simdscan::scalar::CountByte(text.data(), text.size(), '\n') == simdscan::CountByte(text, '\n'));

				for (std::size_t from = 0; from <= size; from += 1 + size / 16)
				{
					REQUIRE
					(
						simdscan::scalar::FindFirstOf(text.data(), text.size(), from, set) ==
						simdscan::FindFirstOf(text, from, set)
					);
				}
			}
		}
	}

	// Every byte value, alone at every offset of a three-block buffer: block edges and the tail.
	const std::size_t size = 3 * 32 + 7;

	for (int value = 0; value < 256; value += 17)
	{
		for (std::size_t at = 0; at < size; ++at)
		{
			std::string text(size, value == 'a' ? 'b' : 'a');
			text[at] = static_cast<char>(value);
			const char bytes[1] = { static_cast<char>(value) };
			const simdscan::ByteSet set(std::string_view(bytes, 1));
			std::vector<u32> found;
			simdscan::CollectPositions(text, set, found);
			REQUIRE(found == std::vector<u32>{ static_cast<u32>(at) });
			REQUIRE(simdscan::FindFirstOf(text, 0, set) == at);
			REQUIRE(simdscan::CountByte(text, static_cast<char>(value)) == 1);
		}
	}

	MESSAGE("byte scan backend: " << std::string(simdscan::BACKEND));
}

TEST_CASE("the TOML reader takes the LintRules.toml subset and refuses the rest")
{
	prismlint::TOMLValue document;
	std::string error;
	REQUIRE(prismlint::ParseTOML
	(
		"# c\n[a]\nx = 1 # c\ny = \"s\\t\\u00e9\"\nz = 'raw\\'\nl = [\n  \"a\", # c\n  \"b\",\n]\n"
		"t = { \"k:F\" = { max = 2, reason = \"r\" } }\nb = false\n[[r]]\nid = \"one\"\n[[r]]\nid = \"two\"\n",
		document,
		error
	));

	const prismlint::TOMLValue* a = document.Find("a");
	REQUIRE(a != nullptr);
	CHECK(a->Find("x")->m_Integer == 1);
	CHECK(a->Find("y")->m_String == "s\t\xC3\xA9");
	CHECK(a->Find("z")->m_String == "raw\\");
	CHECK(a->Find("l")->m_Items.size() == 2);
	CHECK(a->Find("t")->Find("k:F")->Find("max")->m_Integer == 2);
	CHECK(a->Find("b")->m_Type == prismlint::TOMLType::Boolean);
	CHECK(document.Find("r")->m_Items.size() == 2);
	CHECK(document.Find("r")->m_Items[1].Find("id")->m_String == "two");

	const char* refused[] =
	{
		"a.b = 1\n",
		"x = 1\nx = 2\n",
		"x = 1.5\n",
		"x = \"\"\"m\"\"\"\n",
		"x = \"open\n",
		"x = { a = 1,\n b = 2 }\n",
		"[t]\n[t]\n",
		"x = 1 y = 2\n",
		"x = 01\n",
		"x = nope\n",
		"x = [1 2]\n",
		"x = 1979-05-27\n",
	};

	for (const char* text : refused)
	{
		CAPTURE(text);
		CHECK_FALSE(prismlint::ParseTOML(text, document, error));
		CHECK(Has(error, "line "));
	}
}

TEST_CASE("the LintRules.toml schema refuses typos and missing folders")
{
	CHECK(Has(Problem("[control_nesting]\nmax_depth = 3\nmax_line = 9\n"), "unknown key(s) max_line"));

	CHECK(Has(Problem("[acronym]\n"), "unknown table [acronym]"));
	CHECK(Has(Problem("[control_nesting]\n"), "missing required key max_depth"));
	CHECK(Has(Problem("[control_nesting]\nmax_depth = \"3\"\n"), "[control_nesting].max_depth must be a int"));

	CHECK(Has(Problem("[control_nesting]\nmax_depth = true\n"), "max_depth must be a int"));
	CHECK(Has(Problem("[local_types]\nallowed = { \"A.cpp:F\" = { mx = 1 } }\n"), "unknown key(s) mx"));

	CHECK(Has(Problem("[[regex_rules]]\nid = \"r\"\ndir = [\"S\"]\npattern = \"x\"\nmessage = \"m\"\n"), "unknown key(s) dir"));

	CHECK(Has(Problem("", {}, true), "missing table [format]"));
	const std::string regex = "[[regex_rules]]\nid = \"{}\"\ndirs = [\"Source\"]\npattern = \"x\"\nmessage = \"m\"\n";
	const auto rule = [&](const std::string& name) { return std::string(regex).replace(regex.find("{}"), 2, name); };

	CHECK(Has(Problem(rule("dup") + rule("dup")), "'dup' is used twice"));
	CHECK(Has(Problem(rule("acronyms")), "'acronyms' is the name of a built-in"));
	CHECK(Has(Problem(rule("nesting")), "'nesting' is the name of a built-in"));

	TempTree tree;
	fs::create_directories(tree.m_Root / "Source");
	const std::string lengths =
		"[function_length]\nmax_lines = 9\nscan_dirs = [\"Source\"{}]\nsuffixes = [\".cpp\"]\nbaseline = \"b\"\n";
	CHECK
	(
		Has(Problem(std::string(lengths).replace(lengths.find("{}"), 2, ", \"Sorce\""), tree.m_Root), "'Sorce' does not exist")
	);

	CHECK(Problem(std::string(lengths).replace(lengths.find("{}"), 2, ""), tree.m_Root).empty());
	std::vector<std::string> paths;
	std::string error;
	CHECK_FALSE(prismlint::ScanPaths(tree.m_Root, { "Nope" }, {}, {}, paths, error));
	CHECK(Has(error, "'Nope'"));
}

TEST_CASE("the repository's LintRules.toml is valid")
{
	const fs::path root = fs::path(PRISMLINT_REPOSITORY_ROOT);
	prismlint::LintConfig config;
	std::string error;
	REQUIRE_MESSAGE(prismlint::LoadConfig(root / "Tools/LintRules.toml", root, config, error), error);
	CHECK(config.m_ControlNesting.m_MaxDepth > 0);
	CHECK(config.m_FunctionLength.m_MaxLines > 0);
	CHECK_FALSE(config.m_Acronyms.m_Preferred.empty());
}

TEST_CASE("blanking keeps offsets and newlines")
{
	CHECK(prismlint::BlankCommentsAndLiterals("a // b\nc") == "a     \nc");
	CHECK(prismlint::BlankCommentsAndLiterals("a /* b\n */c") == "a     \n   c");
	CHECK(prismlint::BlankCommentsAndLiterals("x = \"a\\\"b\"; y") == "x =       ; y");
	CHECK(prismlint::BlankCommentsAndLiterals("int a = 1'000; char c = '}';") == "int a = 1'000; char c =    ;");

	CHECK
	(
		prismlint::BlankCommentsAndLiterals("auto a = R\"x(std::mutex \")\" )x\"; int b;") ==
		"auto a = R                     ; int b;"
	);

	CHECK
	(
		prismlint::StripPreprocessor("#define A \\\n  B\nint x;\n  # if 1\n") ==
		std::string(11, ' ') + "\n" + std::string(3, ' ') + "\nint x;\n" + std::string(8, ' ') + "\n"
	);

	CHECK(prismlint::NormalizeSource("a\r\nb\rc") == "a\nb\nc");
}

TEST_CASE("the function scanner finds what Tools/Lint.py finds")
{
	CHECK(FunctionLengths("void F()\n{\n\tx();\n\tx();\n\tx();\n\tx();\n\tx();\n}\n") == std::vector<int>{ 7 });

	CHECK
	(
		FunctionNames("template <class T, typename U>\nT Get(T value)\n{\n\treturn value;\n}\n") ==
		std::vector<std::string>{ "Get" }
	);

	CHECK
	(
		FunctionNames("struct Box\n{\npublic:\n\tint Size() const\n\t{\n\t\treturn 1;\n\t}\n};\n") ==
		std::vector<std::string>{ "Box::Size" }
	);

	CHECK(FunctionNames("void Box::Grow(int a)\n{\n}\n") == std::vector<std::string>{ "Box::Grow" });

	CHECK(FunctionNames("Box::Box(int a) : m_A(a), m_B(F(a))\n{\n}\n") == std::vector<std::string>{ "Box::Box" });

	CHECK(FunctionNames("VK_DEFINE_HANDLE(X)\nnamespace render\n{\nvoid F()\n{\n}\n}\n") == std::vector<std::string>{ "F" });

	CHECK(FunctionNames("META_STRUCT(Foo)\n{\n\tint a;\n};\n").empty());
	CHECK(FunctionNames("const int TABLE[] = { F(1), 2 };\nauto g = [](int a) { return a; };\n").empty());

	CHECK(FunctionNames("extern \"C\"\n{\nvoid F()\n{\n}\n}\n") == std::vector<std::string>{ "F" });
	CHECK
	(
		FunctionLengths("#define OPEN {\nvoid F()\n{\n\tconst char* a = \"{\";\n\t// }\n\tchar b = '}';\n}\n") ==
		std::vector<int>{ 5 }
	);

	CHECK(FunctionNames("void F()\n{\n\tauto g = []() {\n\t\treturn 1;\n\t};\n}\n") == std::vector<std::string>{ "F" });

	CHECK
	(
		FunctionNames("auto F() -> struct Result\n{\n\tstruct Local\n\t{\n\t};\n\treturn {};\n}\n") ==
		std::vector<std::string>{ "F" }
	);

	CHECK(FunctionNames("auto F(int a) noexcept -> int\n{\n\treturn a;\n}\n") == std::vector<std::string>{ "F" });

	CHECK(FunctionNames("bool operator==(A a, A b)\n{\n\treturn true;\n}\n") == std::vector<std::string>{ "operator==" });

	CHECK(FunctionNames("struct alignas(16) Box\n{\n\tvoid F()\n\t{\n\t}\n};\n") == std::vector<std::string>{ "Box::F" });

	CHECK
	(
		FunctionNames("Box::~Box()\n{\n}\nbool Box::operator()(int a) const\n{\n}\n") ==
		std::vector<std::string>{ "Box::~Box", "operator()" }
	);

	CHECK
	(
		FunctionNames("namespace a::b\n{\nclass PRISMLAB_API C\n{\n\tvoid F()\n\t{\n\t}\n};\n}\n") ==
		std::vector<std::string>{ "PRISMLAB_API::F" }
	);
}

TEST_CASE("local types")
{
	CHECK
	(
		LocalTypes("auto F() -> struct Result\n{\n\tstruct Local\n\t{\n\t};\n\treturn {};\n}\n") ==
		std::vector<std::string>{ "Local" }
	);

	CHECK(LocalTypes("void F()\n{\n\tstruct Local\n\t{\n\t\tint a;\n\t};\n}\n") == std::vector<std::string>{ "Local" });

	CHECK(LocalTypes("void F()\n{\n\tclass D final : public Base\n\t{\n\t};\n}\n") == std::vector<std::string>{ "D" });

	CHECK
	(
		LocalTypes("void F()\n{\n\tstruct Local : Base<decltype(G(1))>\n\t{\n\t};\n}\n") == std::vector<std::string>{ "Local" }
	);

	CHECK(LocalTypes("void F()\n{\n\tstruct\n\t{\n\t\tint a;\n\t} pair;\n}\n") == std::vector<std::string>{ "(unnamed)" });

	CHECK
	(
		LocalTypes("void F()\n{\n\tauto g = []() {\n\t\tunion U\n\t\t{\n\t\t};\n\t};\n}\n") == std::vector<std::string>{ "U" }
	);

	CHECK(LocalTypes("void F()\n{\n\tenum class Mode\n\t{\n\t\tA\n\t};\n}\n").empty());
	CHECK(LocalTypes("void F()\n{\n\tstruct stat info;\n\tstat(\"x\", &info);\n}\n").empty());
	CHECK(LocalTypes("void F()\n{\n\tconst char* a = \"struct X { };\";\n}\n").empty());
	CHECK(LocalTypes("struct Box\n{\n\tint a;\n};\nvoid F()\n{\n}\n").empty());
	CHECK(LocalTypes("void F()\n{\n\tclass UiPanel* p = nullptr;\n}\n").empty());
}

TEST_CASE("control nesting")
{
	using Depth = std::pair<u32, u32>;
	CHECK(NestingOf("int a = 1;\n{\n\ta = 2;\n}") == Depth{ 0, 0 });
	CHECK(NestingOf("if (a)\n{\nfor (;;)\n{\nwhile (b)\n{\nswitch (c)\n{\n}\n}\n}\n}") == Depth{ 4, 8 });

	CHECK(NestingOf("if (a) { } else if (b) { } else { if (c) { } }") == Depth{ 2, 1 });
	CHECK(NestingOf("do { if (a) { } } while (b);") == Depth{ 2, 1 });
	CHECK(NestingOf("switch (a) { case B::C: { if (b) { } break; } default: { { } } }") == Depth{ 2, 1 });

	CHECK(NestingOf("switch (a) { case 1: if (b) { } }") == Depth{ 2, 1 });
	CHECK(NestingOf("switch (a) { case f ? 1 : 2: if (b) { } }") == Depth{ 2, 1 });
	CHECK(NestingOf("if (a == T{1}) { for (int v : {1, 2}) { } }") == Depth{ 2, 1 });
	CHECK(NestingOf("if (a) { auto g = [] { if (b) { } }; }") == Depth{ 2, 1 });
	CHECK(NestingOf("for (;;) { G([&] { while (x) { } }); }") == Depth{ 2, 1 });
	CHECK(NestingOf("if (a) for (;;) { }") == Depth{ 1, 1 });
	CHECK(NestingOf("int t[] = { 1, 2 };\nFoo f{ 3 };\nreturn Foo{ 4 };") == Depth{ 0, 0 });
	CHECK(NestingOf("if constexpr (A) { if (b) [[likely]] { } }") == Depth{ 2, 1 });
	CHECK(NestingOf("// if (a) {\nconst char* s = \"for (;;) {\";") == Depth{ 0, 0 });

	// #if ... #else: the branches are alternatives, only the first is walked (each opens one brace the shared tail closes)
	CHECK
	(
		NestingOf("if (a)\n{\n#if X\n\tfor (;;)\n\t{\n#else\n\twhile (b)\n\t{\n#endif\n\t\tif (c)\n\t\t{\n\t\t}\n\t}\n}") ==
		Depth{ 3, 11 }
	);

	CHECK(NestingOf("if (a)\n{\n#if X\n\tfor (;;)\n\t{\n\t}\n#endif\n}") == Depth{ 2, 5 });
	CHECK
	(
		NestingOf("if (a)\n{\n#if X\n#if Y\n\tfor (;;)\n\t{\n#else\n\twhile (b)\n\t{\n#endif\n#else\n\tif (c)\n\t{\n#endif\n"
				  "\t\tif (d)\n\t\t{\n\t\t}\n\t}\n}") == Depth{ 3, 16 }
	);

	CHECK(NestingOf("#if X\nfor (;;)\n{\n#elif Y\nwhile (b)\n{\n#else\nif (c)\n{\n#endif\n\tif (d) { }\n}") == Depth{ 2, 11 });
	// a deeper later branch is not counted
	CHECK(NestingOf("#if X\nif (a) { }\n#else\nif (a) { if (b) { if (c) { } } }\n#endif") == Depth{ 1, 2 });
	// the braces of the branches never balance over all branches (the scan finds no end of the function)
	CHECK(NestingOf("#if A\nif (x)\n{\n#else\nif (y)\n{\n#endif\n\tg();\n}") == Depth{ 1, 3 });
	// the closing brace found over all branches sits in the #else branch, the #endif follows it
	CHECK(NestingOf("if (a)\n{\n#if X\n\tg();\n\t}\n#else\n\th();\n\t}\n#endif") == Depth{ 1, 2 });
	// an empty #else branch
	CHECK(NestingOf("if (a)\n{\n#if X\n\tg();\n#else\n#endif\n}") == Depth{ 1, 2 });
	// the #else branch closes the function and goes on with a second function: only the first branch belongs to F
	CHECK
	(
		NestingOfFirst("void F()\n{\n#if X\n\tif (a) { }\n#else\n\t}\nvoid G()\n{\n\tif (b) { if (c) { } }\n#endif\n}\n") ==
		Depth{ 1, 2 }
	);

	CHECK
	(
		NestingOfFirst("void F()\n{\n#if X\n\tif (a) { }\n#else\n}\nvoid G()\n{\n\tif (b) { if (c) { } }\n#endif\n}\n") ==
		Depth{ 1, 2 }
	);

	CHECK(prismlint::IsControlHead("case f ? 1 : 2: if (b)"));
	CHECK(prismlint::IsControlHead("else"));
	CHECK_FALSE(prismlint::IsControlHead("std::vector<int> v"));
	CHECK_FALSE(prismlint::IsControlHead("format(x)"));
}

TEST_CASE("hot containers")
{
	CHECK(ContainerLines("std::map<int, int> m;\n") == std::vector<std::string>{ "1:map" });
	CHECK(ContainerLines("int a;\nstd::mutex m;\n") == std::vector<std::string>{ "2:mutex" });
	CHECK(ContainerLines("// std::function\nchar* a = \"std::set\";\n/* std::mutex */\n").empty());
	CHECK(ContainerLines("std :: mutex m;\n").size() == 1);
	CHECK(ContainerLines("int a;\nstd\n::\nmutex m;\n") == std::vector<std::string>{ "2:mutex" });
	CHECK(ContainerLines("int a = 1'000; std::mutex x; auto b = 2'000;\n").size() == 1);
	CHECK(ContainerLines("char a = '\"'; char b = 'x'; // std::mutex\n").empty());
	CHECK(ContainerLines("auto a = R\"x(std::mutex \")\" std::set)x\"; int b;\n").empty());
	CHECK(ContainerLines("auto a = R\"(std::map)\"; std::mutex m;\n").size() == 1);
	CHECK(ContainerLines("std::shared_timed_mutex m; std::recursive_timed_mutex n; std::map_x y; mystd::map z;\n").size() == 2);
}

TEST_CASE("acronyms")
{
	using Names = std::vector<std::pair<std::string, std::string>>;
	CHECK
	(
		AcronymNames("void DrawUi();\n") ==
		Names{
			{ "function", "DrawUi" },
		}
	);

	CHECK
	(
		AcronymNames("class Panel\n{\npublic:\n\tvirtual void DrawUi() = 0;\n\tGpuBuffer* MakeGpu() const override;\n"
					 "\tPanel(const Panel&) = delete;\n\tstatic int IdOf(int a);\n};\n") ==
		Names{
			{ "function", "DrawUi" },
			{ "function", "MakeGpu" },
			{ "function", "IdOf" },
		}
	);

	CHECK
	(
		AcronymNames("extern \"C\" void LoadPng(int a);\ntemplate <class T>\nT ReadJson(const char* a);\n") ==
		Names{
			{ "function", "LoadPng" }, // the sample spells PNG in title case on purpose: that is the finding
			{ "function", "ReadJson" },
		}
	);

	CHECK(AcronymNames("META_DECLARE(UiThing);\nint value = MakeUi(1);\nvoid F()\n{\n\tDrawUi();\n\tauto g = GpuOf(2);\n}\n")
			  .empty());

	CHECK
	(
		AcronymNames("void F(struct UiState* s);\nvoid G()\n{\n\tclass UiPanel* p = nullptr;\n\tenum IdKind k{};\n}\n").empty()
	);

	CHECK(AcronymNames("class UiPanel* p;\n").empty());
	CHECK
	(
		AcronymNames("class UiPanel;\nstruct GpuBuffer : Base\n{\n};\nclass IdTable final\n{\n};\nenum class PngMode : int;\n"
		) ==
		Names{
			{ "type", "UiPanel" },
			{ "type", "GpuBuffer" },
			{ "type", "IdTable" },
			{ "type", "PngMode" },
		}
	);

	CHECK
	(
		AcronymNames("using namespace Ui;\nclass Box\n{\n\tfriend class UiPanel;\n\tfriend struct\n\t\tGpuState;\n};\n").empty()
	);

	CHECK
	(
		AcronymNames("namespace Ir::Detail::inline Ui\n{\n}\nnamespace Json = Ir::Detail;\n") ==
		Names{
			{ "type", "Ir" },
			{ "type", "Ui" },
			{ "type", "Json" },
		}
	);

	CHECK
	(
		AcronymNames("namespace a::UiB {}\n") ==
		Names{
			{ "type", "UiB" },
		}
	);

	CHECK
	(
		AcronymNames("namespace Ir\n{\nclass PRISMLAB_API LodTable;\nusing JsonValue = int;\nenum class PngMode { };\n"
					 "void Panel::DrawUi()\n{\n\tint uiScale = 0;\n}\n}\n") ==
		Names{
			{ "type", "Ir" },
			{ "type", "LodTable" },
			{ "type", "JsonValue" },
			{ "type", "PngMode" },
			{ "function", "DrawUi" },
		}
	);

	CHECK(AcronymNames("// class UiPanel\nvoid F()\n{\n\tDrawUi(\"struct UiX\");\n}\n").empty());
	CHECK(prismlint::AcronymProblem("UiPanel", SELFTEST_PREFERRED) == "write UI, not Ui");
	CHECK(prismlint::AcronymProblem("UIPanel", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("uiScale", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("Uint32", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("Iron", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("GpuId", SELFTEST_PREFERRED) == "write GPU, not Gpu, write ID, not Id");
	CHECK(prismlint::AcronymProblem("GPUID", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("UI_ID", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("SdlTextureUpload", SELFTEST_PREFERRED) == "write SDL, not Sdl");
	CHECK(prismlint::AcronymProblem("MsdfTextRenderer", SELFTEST_PREFERRED) == "write MSDF, not Msdf");
	CHECK(prismlint::AcronymProblem("SDLTextureUpload", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::AcronymProblem("MSDFTextRenderer", SELFTEST_PREFERRED).empty());
	CHECK(prismlint::FileStem("Source/X/IblBaker.cpp") == "IblBaker");
	CHECK(prismlint::FileSuffix("Source/a.tar.gz") == ".gz");
	CHECK(prismlint::FileSuffix("Source/.gitignore").empty());

	// The acronyms of the file and folder name check; a digit after the acronym is its own word (KTX2, not Ktx2).
	const std::vector<std::string> pathAcronyms = { "CLI", "DXC", "GDB", "KTX", "LLDB", "SPIRV", "TOML", "DOD" };
	CHECK(prismlint::AcronymProblem("Cli", pathAcronyms) == "write CLI, not Cli");
	CHECK(prismlint::AcronymProblem("Lldb", pathAcronyms) == "write LLDB, not Lldb");
	CHECK(prismlint::AcronymProblem("Gdb", pathAcronyms) == "write GDB, not Gdb");
	CHECK(prismlint::AcronymProblem("DxcInProcess", pathAcronyms) == "write DXC, not Dxc");
	CHECK(prismlint::AcronymProblem("KtxShim", pathAcronyms) == "write KTX, not Ktx");
	CHECK(prismlint::AcronymProblem("TextureKtx2Writer", pathAcronyms) == "write KTX, not Ktx");
	CHECK(prismlint::AcronymProblem("VulkanSpirv", pathAcronyms) == "write SPIRV, not Spirv");
	CHECK(prismlint::AcronymProblem("TomlLite", pathAcronyms) == "write TOML, not Toml");
	CHECK(prismlint::AcronymProblem("DodParallelBench", pathAcronyms) == "write DOD, not Dod");
	CHECK(prismlint::AcronymProblem("CLI", pathAcronyms).empty());
	CHECK(prismlint::AcronymProblem("TextureKTX2Writer", pathAcronyms).empty());
	CHECK(prismlint::AcronymProblem("Click", pathAcronyms).empty());
	CHECK(prismlint::AcronymProblem("Dodge", pathAcronyms).empty());
}

// Folder names are checked like file names: one finding per folder (kind "folder", the folder path as its name), made with
// the first file below it, for files of any suffix; fixed or exempt folders and file-only trees stay quiet.
TEST_CASE("acronyms in folder names are reported once per folder")
{
	TempTree tree;
	const std::string wrong = "Source/Cli"; // path-names: ignore (the spelling that the rule reports)
	tree.Write(wrong + "/Main.cpp", "void Main()\n{\n}\n");
	tree.Write(wrong + "/Options.cpp", "void Options()\n{\n}\n");
	tree.Write(wrong + "/Tests/Check.cpp", "void Check()\n{\n}\n");
	tree.Write("Source/Debug/Gdb/printers.py", "x = 1\n");
	tree.Write("Source/UI/Panel.cpp", "void Panel()\n{\n}\n");
	tree.Write("Source/Plain/Clean.cpp", "void Clean()\n{\n}\n");
	tree.Write("Source/ThirdParty/Lldb/vendor.py", "x = 1\n");
	tree.Write("Tools/AcronymBaseline.tsv", "# header\n");

	const std::string rules =
		"[acronyms]\npreferred = [\"CLI\", \"GDB\", \"LLDB\", \"UI\"]\nscan_dirs = [\"Source\"]\nexempt_parts = [\"ThirdParty\"]\n"
		"baseline = \"Tools/AcronymBaseline.tsv\"\n";

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "folder " + wrong + ": write CLI, not Cli\n"));
	CHECK(Has(report.m_Output, "folder Source/Debug/Gdb: write GDB, not Gdb\n"));
	CHECK_FALSE(Has(report.m_Output, "Lldb"));
	CHECK_FALSE(Has(report.m_Output, wrong + "/Tests:"));
	CHECK(Has(report.m_Output, "acronyms: 2 title-case acronyms in PascalCase names (0 baseline rows)\n"));

	const std::size_t first = report.m_Output.find("folder " + wrong + ":");
	REQUIRE(first != std::string::npos);
	CHECK(report.m_Output.find("folder " + wrong + ":", first + 1) == std::string::npos);

	const std::string namesOff = std::string(rules) + "check_filenames = false\n";
	REQUIRE_MESSAGE(RunTree(tree, namesOff, {}, report, error), error);
	CHECK(report.m_FailedRules == 0);
}

TEST_CASE("a run over a synthetic tree reports like Tools/Lint.py")
{
	TempTree tree;
	tree.Write("Source/UiPanel.cpp", "namespace Ui\n{\nstruct NodeId\n{\n};\n}\nint uiScale = 1;\n");

	tree.Write("Source/Deep.cpp", "void Deep()\n{\nif (a) { if (b) { } }\n}\n");
	tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"x\");\n\t// printf(\"comment\");\n}\n");
	tree.Write("Source/ThirdParty/IdThing.cpp", "struct UiVendor\n{\n};\n");
	tree.Write
	(
		"Tools/AcronymBaseline.tsv",
		"# header\nSource/UiPanel.cpp\tfile\tUiPanel\nSource/UiPanel.cpp\ttype\tNodeId\nSource/UiPanel.cpp\ttype\tUi\n"
	);

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, TREE_RULES, {}, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK
	(
		report.m_Output ==
		"hot containers: 0 banned uses in 1 hot modules\n"
		"functions: 2 in 4 files, 0 over 5 lines (0 baseline rows)\n"
		"local types: 0 function-local types (0 allowed)\n"
		"control nesting: deepest 2 (limit 1, 1 allowed deeper)\n"
		"acronyms: 3 title-case acronyms in PascalCase names (3 baseline rows)\n"
		"no-printf: 1 matches (1 allowed)\n"
	);

	tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"x\");\n\tprintf(\"y\");\n}\nvoid GpuIdle()\n{\n}\n");

	fs::remove(tree.m_Root / "Source/UiPanel.cpp");
	REQUIRE_MESSAGE(RunTree(tree, TREE_RULES, {}, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "Source/Log.cpp:3: printf: use the log layer\nSource/Log.cpp:4: printf: use the log layer\n"));

	CHECK(Has(report.m_Output, "Source/UiPanel.cpp: file UiPanel is fixed: drop its row from AcronymBaseline.tsv\n"));

	CHECK_FALSE(Has(report.m_Output, "Deep nests"));

	REQUIRE(RunTree(tree, TREE_RULES, { "nesting" }, report, error));
	CHECK(report.m_Output.starts_with("control nesting:"));
	CHECK_FALSE(RunTree(tree, TREE_RULES, { "nope" }, report, error));
	CHECK(Has(error, "unknown lint rule(s) nope"));

	const std::string broken =
		"[[regex_rules]]\nid = \"broken\"\ndirs = [\"Source\"]\npattern = \"(unclosed\"\nmessage = \"m\"\n";
	REQUIRE(RunTree(tree, broken, {}, report, error));
	CHECK(report.m_FailedRules == 1);
	CHECK(report.m_Output.starts_with("broken: invalid pattern '(unclosed'"));

	const std::string off = std::string(TREE_RULES) +
		"[[regex_rules]]\nid = \"off\"\nenabled = false\ndirs = [\"Source\"]\npattern = \"x\"\nmessage = \"ran\"\n";
	REQUIRE(RunTree(tree, off, {}, report, error));
	CHECK_FALSE(Has(report.m_Output, "ran"));
	CHECK_FALSE(RunTree(tree, off, { "off" }, report, error));
	CHECK(Has(error, "off are disabled"));
}

TEST_CASE("files sort like Python's sorted(rglob)")
{
	TempTree tree;
	tree.Write("Source/a-c.cpp", "");
	tree.Write("Source/a/b.cpp", "");
	tree.Write("Source/B.cpp", "");
	tree.Write("Source/a.txt", "");
	tree.Write("Source/Tests/T.cpp", "");
	std::vector<std::string> paths;
	std::string error;
	REQUIRE(prismlint::ScanPaths(tree.m_Root, { "Source" }, { ".cpp" }, { "Tests" }, paths, error));
#ifdef _WIN32
	CHECK(paths == std::vector<std::string>{ "Source/a/b.cpp", "Source/a-c.cpp", "Source/B.cpp" });
#else
	CHECK(paths == std::vector<std::string>{ "Source/B.cpp", "Source/a/b.cpp", "Source/a-c.cpp" });
#endif
}

TEST_CASE("overlapping scan folders list and judge each file once")
{
	TempTree tree;
	tree.Write("Source/Top.cpp", "void Top()\n{\n\tprintf(\"t\");\n}\n");
	tree.Write("Source/UI/Panel.cpp", "void Panel()\n{\n\tprintf(\"p\");\n}\n");
	std::vector<std::string> paths;
	std::string error;
	REQUIRE(prismlint::ScanPaths(tree.m_Root, { "Source", "Source/UI" }, { ".cpp" }, {}, paths, error));
	CHECK(paths.size() == 2);

	const std::string rules =
		"[function_length]\nmax_lines = 5\nscan_dirs = [\"Source\", \"Source/UI\"]\nsuffixes = [\".cpp\"]\n"
		"baseline = \"Tools/FunctionLengthBaseline.tsv\"\n"
		"[[regex_rules]]\nid = \"no-printf\"\ndirs = [\"Source\", \"Source/UI\", \"Source\"]\nsuffixes = [\".cpp\"]\n"
		R"(pattern = '\bprintf\s*\(')"
		"\nmessage = \"printf\"\nmax_uses = 2\n";
	prismlint::RunReport report;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK(Has(report.m_Output, "functions: 2 in 2 files"));
	CHECK(Has(report.m_Output, "no-printf: 2 matches (2 allowed)"));
}

TEST_CASE("header comments require a blank line")
{
	TempTree tree;
	tree.Write("Source/Bad.cpp", "// header\n// details\n#include <x>\n");
	tree.Write("Source/Good.cpp", "// header\n// details\n\n#include <x>\n");
	tree.Write("Source/NoHeader.cpp", "#include <x>\n");
	tree.Write("Source/BadCRLF.h", "// header\r\n// details\r\nint x;\r\n");
	tree.Write("Source/GoodCRLF.hlsl", "// header\r\n \t\r\ncode\r\n");
	tree.Write("Source/Bad.hlsli", "// header\ncode\n");
	tree.Write("Source/End.cpp", "// header\n// last");
	tree.Write("Source/EndNewline.cpp", "// header\n");
	tree.Write("Source/EndSpaces.cpp", "// header\n \t");
	tree.Write("Source/BadByteOrderMark.cpp", "\xEF\xBB\xBF// header\n#include <x>\n");
	tree.Write("Source/Indented.cpp", " // not a header\ncode\n");
	tree.Write("Source/ThirdParty/Skip.cpp", "// header\ncode\n");
	tree.Write("Source/thirdparty/Skip.cpp", "// header\ncode\n");
	tree.Write("Source/build/Skip.cpp", "// header\ncode\n");
	tree.Write("Source/Golden/Skip.cpp", "// header\ncode\n");
	tree.Write("Source/Malformed/Skip.cpp", "// header\ncode\n");
	tree.Write("Source/Skip.hpp", "// header\ncode\n");
	const std::string rules =
		"[header_comment_spacing]\ndirs = [\"Source\"]\nsuffixes = [\".h\", \".cpp\", \".hlsl\", \".hlsli\"]\n"
		"exempt_parts = [\"ThirdParty\", \"thirdparty\", \"build\", \"Golden\", \"Malformed\"]\n";
	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "Source/Bad.cpp:1: add a blank line after the header comment"));
	CHECK(Has(report.m_Output, "Source/BadCRLF.h:1:"));
	CHECK(Has(report.m_Output, "Source/Bad.hlsli:1:"));
	CHECK(Has(report.m_Output, "Source/BadByteOrderMark.cpp:1:"));
	CHECK(Has(report.m_Output, "header_comment_spacing: 4 matches (0 allowed)"));
	CHECK_FALSE(Has(report.m_Output, "Source/Good.cpp"));
	CHECK_FALSE(Has(report.m_Output, "Source/NoHeader.cpp"));
	CHECK_FALSE(Has(report.m_Output, "Skip"));
	CHECK_FALSE(Has(report.m_Output, "Source/End"));
	CHECK_FALSE(Has(report.m_Output, "Source/GoodCRLF"));
	CHECK_FALSE(Has(report.m_Output, "Source/Indented"));
	REQUIRE_MESSAGE(RunTree(tree, rules, { "header_comment_spacing" }, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK_FALSE(RunTree(tree, rules + "enabled = false\n", { "header_comment_spacing" }, report, error));
	CHECK(Has(error, "disabled"));
}

TEST_CASE("baseline counts are whole decimal numbers")
{
	i64 count = 0;
	CHECK(prismlint::ParseBaselineCount("42", count));
	CHECK(count == 42);
	CHECK(prismlint::ParseBaselineCount("-3", count));
	CHECK(count == -3);

	for (const char* bad : { "", "999junk", "12 ", " 12", "+1", "1.5", "x", "99999999999999999999" })
	{
		CAPTURE(bad);
		CHECK_FALSE(prismlint::ParseBaselineCount(bad, count));
	}

	TempTree tree;
	tree.Write("Source/A.cpp", "void A()\n{\n}\n");
	tree.Write("Tools/FunctionLengthBaseline.tsv", "Source/A.cpp\tA\t999junk\n");
	const std::string rules = "[function_length]\nmax_lines = 5\nscan_dirs = [\"Source\"]\nsuffixes = [\".cpp\"]\n"
							  "baseline = \"Tools/FunctionLengthBaseline.tsv\"\n";
	prismlint::RunReport report;
	std::string error;
	CHECK_FALSE(RunTree(tree, rules, {}, report, error));
	CHECK(Has(error, "baseline count is not a whole number: '999junk'"));
}

TEST_CASE("TOML unicode escapes must be scalar values")
{
	prismlint::TOMLValue document;
	std::string error;
	// raw strings: the TOML text holds the backslash escapes, not the characters
	REQUIRE(prismlint::ParseTOML
	(
		R"(a = "\uD7FF")"
		"\n"
		R"(b = "\uE000")"
		"\n"
		R"(c = "\U0010FFFF")"
		"\n",
		document,
		error
	));

	CHECK(document.Find("b")->m_String == "\xEE\x80\x80");

	for (const char* text : { R"(x = "\uD800")", R"(x = "\uDFFF")", R"(x = "\U0000DC00")" })
	{
		CAPTURE(text);
		CHECK_FALSE(prismlint::ParseTOML(text, document, error));
		CHECK(Has(error, "surrogate"));
	}
}

TEST_CASE("given contents (the git index of --staged) win over the working tree")
{
	TempTree tree;
	// the unstaged working-tree edit hides the call
	tree.Write("Source/Log.cpp", "void Log()\n{\n}\n");

	const std::string rules = "[[regex_rules]]\nid = \"no-printf\"\ndirs = [\"Source\"]\nsuffixes = [\".cpp\"]\n"
							  "pattern = 'printf'\nmessage = \"printf\"\n";
	prismlint::TOMLValue document;
	std::string error;
	REQUIRE(prismlint::ParseTOML(rules, document, error));
	REQUIRE(prismlint::ValidateRules(document, tree.m_Root, false).empty());

	prismlint::RunOptions options;
	options.m_Root = tree.m_Root;
	options.m_HasFileFilter = true;
	options.m_Files = { "Source/Log.cpp" };
	options.m_HasContents = true;
	options.m_Contents["Source/Log.cpp"] = "void Log()\n{\n\tprintf(\"staged\");\n}\n";
	prismlint::RunReport report;
	REQUIRE_MESSAGE(prismlint::RunLint(prismlint::BuildConfig(document), options, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "Source/Log.cpp:3: printf"));
}

TEST_CASE("--changed prints every finding of the selected files even under the allowance, and judges nothing more")
{
	TempTree tree;
	tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"a\");\n\tprintf(\"b\");\n}\n");
	tree.Write("Source/Other.cpp", "void Other()\n{\n\tprintf(\"c\");\n}\n");

	// the allowance of 10 covers all three uses, so a plain filtered run prints none of them
	const std::string rules = "[[regex_rules]]\nid = \"no-printf\"\ndirs = [\"Source\"]\nsuffixes = [\".cpp\"]\n"
							  "pattern = 'printf'\nmessage = \"printf\"\nmax_uses = 10\n";
	prismlint::TOMLValue document;
	std::string error;
	REQUIRE(prismlint::ParseTOML(rules, document, error));
	REQUIRE(prismlint::ValidateRules(document, tree.m_Root, false).empty());

	prismlint::RunOptions options;
	options.m_Root = tree.m_Root;
	options.m_HasFileFilter = true;
	options.m_Files = { "Source/Log.cpp" };
	prismlint::RunReport report;
	REQUIRE_MESSAGE(prismlint::RunLint(prismlint::BuildConfig(document), options, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK_FALSE(Has(report.m_Output, "Source/Log.cpp:3: printf"));
	// the allowance is for the whole tree, so two uses in one file do not mean that it can go down
	CHECK_FALSE(Has(report.m_Output, "lower its max_uses"));

	options.m_PrintAllMatches = true;
	REQUIRE_MESSAGE(prismlint::RunLint(prismlint::BuildConfig(document), options, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK(Has(report.m_Output, "Source/Log.cpp:3: printf"));
	CHECK(Has(report.m_Output, "Source/Log.cpp:4: printf"));
	CHECK_FALSE(Has(report.m_Output, "Source/Other.cpp"));
}

TEST_CASE("nested_anonymous_namespaces counts the files codeformat's pass would change")
{
	TempTree tree;
	// moves: an anonymous namespace inside a named one, nothing in its way (one file with CR LF line endings)
	tree.Write
	(
		"Source/Movable.cpp",
		"namespace app\n{\n\tnamespace\n\t{\n\t\tint Local()\n\t\t{\n\t\t\treturn 1;\n\t\t}\n\t} // namespace\n\n"
		"\tint Public()\n\t{\n\t\treturn Local();\n\t}\n} // namespace app\n"
	);

	tree.Write
	(
		"Source/Crlf.cpp",
		"namespace app\r\n{\r\n\tnamespace\r\n\t{\r\n\t\tint Two()\r\n\t\t{\r\n\t\t\treturn 2;\r\n\t\t}\r\n\t}\r\n}\r\n"
	);

	// stays: already at file scope
	tree.Write
	(
		"Source/Outside.cpp",
		"namespace\n{\n\tint Local()\n\t{\n\t\treturn 1;\n\t}\n}\n\nnamespace app\n{\n\tint Public()\n\t{\n\t\treturn Local();\n\t}\n}\n"
	);

	// stays: the block looks up a name the named namespace declared before it, so codeformat leaves it in place
	tree.Write
	(
		"Source/Blocked.cpp",
		"namespace app\n{\n\tint Shared = 1;\n\n\tnamespace\n\t{\n\t\tint UseShared()\n\t\t{\n\t\t\treturn Shared;\n\t\t}\n\t}\n}\n"
	);

	// not scanned: an exempt folder, and a folder that .codeformat excludes
	const std::string movable = "namespace app\n{\n\tnamespace\n\t{\n\t\tint X()\n\t\t{\n\t\t\treturn 0;\n\t\t}\n\t}\n}\n";
	tree.Write("Source/ThirdParty/Vendor.cpp", movable);
	tree.Write("Source/Golden/Expected.cpp", movable);
	tree.Write("Source/Movable.h", movable);
	tree.Write(".codeformat", "Version: 1\nExclude: [ \"Golden\" ]\n");

	const auto rules = [](int maxAllowed, std::string_view passName = "move-anonymous-namespace")
	{
		return "[nested_anonymous_namespaces]\ndirs = [\"Source\"]\nexempt_parts = [\"ThirdParty\"]\npass_name = \"" +
			std::string(passName) + "\"\nmax_allowed = " + std::to_string(maxAllowed) + "\n";
	};

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules(2), {}, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK(report.m_Output == "anonymous namespaces: 2 .cpp files have one inside a named namespace, as many as allowed\n");

	std::string log;
	std::ifstream((tree.m_Root / "Build/CheckLogs/LintAnonymousNamespace.log").string(), std::ios::binary) >> log;
	CHECK(Has(log, "Crlf.cpp"));

	REQUIRE_MESSAGE(RunTree(tree, rules(3), { "anonymous" }, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK
	(
		report.m_Output ==
		"anonymous namespaces: 2 .cpp files have one inside a named namespace: lower [nested_anonymous_namespaces] max_allowed in "
		"Tools/LintRules.toml from 3 to 2\n"
	);

	REQUIRE_MESSAGE(RunTree(tree, rules(1), { "nested_anonymous_namespaces" }, report, error), error);

	CHECK(report.m_FailedRules == 1);
	CHECK
	(
		report.m_Output ==
		"anonymous namespaces: 2 .cpp files have one inside a named namespace, 1 allowed: move the new one out (list in "
		"Build/CheckLogs/LintAnonymousNamespace.log)\n"
	);

	CHECK_FALSE(RunTree(tree, rules(2, "no-such-pass"), {}, report, error));
	CHECK(Has(error, "CodeFormat has no pass 'no-such-pass'"));

	prismlint::TOMLValue document;
	REQUIRE(prismlint::ParseTOML(rules(2), document, error));
	prismlint::RunOptions options;
	options.m_Root = tree.m_Root;
	options.m_IsDump = true;
	REQUIRE_MESSAGE(prismlint::RunLint(prismlint::BuildConfig(document), options, report, error), error);
	CHECK(report.m_Output == "N\tSource/Crlf.cpp\nN\tSource/Movable.cpp\n");
}

TEST_CASE("simd sequence search matches the scalar reference")
{
	std::mt19937 random(RANDOM_SEED);
	// a small alphabet makes partial matches and real ones common, at every offset of every block
	constexpr std::string_view ALPHABET = "namespce {}";
	constexpr std::string_view NEEDLES[] = { "namespace", "ns", "{", "}}", "namespace {" };

	for (std::size_t size = 0; size <= PARITY_SIZE_MAX; ++size)
	{
		std::string text(size, ' ');

		for (char& c : text)
		{
			c = ALPHABET[random() % ALPHABET.size()];
		}

		for (const std::string_view needle : NEEDLES)
		{
			if (size >= needle.size() && size % 3 == 0)
			{
				text.replace(random() % (size - needle.size() + 1), needle.size(), needle);
			}

			for (std::size_t from = 0; from <= size; from += 7)
			{
				REQUIRE
				(
					simdscan::scalar::FindSequence(text.data(), text.size(), from, needle) ==
					simdscan::FindSequence(text, from, needle)
				);
			}
		}
	}

	CHECK(simdscan::FindSequence("", 0, "ab") == 0);
	CHECK(simdscan::FindSequence("xxabxx", 0, "ab") == 2);
	CHECK(simdscan::FindSequence("xxabxx", 3, "ab") == 6);
	CHECK(simdscan::FindSequence("xx", 5, "ab") == 2);
}

TEST_CASE("the anonymous-namespace pre-filter never rules out a file the pass would list")
{
	const auto may = [](std::string_view text)
	{
		const prismlint::SourceFile file = Prepare(text);

		return prismlint::MayHaveNestedAnonymousNamespace(file.m_Stripped, file.m_Braces);
	};

	// possible: an anonymous namespace inside a named one, however it is written
	CHECK(may("namespace app\n{\nnamespace\n{\nint a;\n}\n}\n"));
	CHECK(may("namespace app::detail { namespace { int a; } }"));
	CHECK(may("namespace a::inline b { namespace { int x; } }")); // C++20 inline specifier after ::
	CHECK(may("namespace a :: inline  b\n{\nnamespace\n{\nint x;\n}\n}\n"));
	CHECK(may("namespace a::inline b::inline c { namespace { } }"));
	CHECK(may("namespace app\r\n{\r\n\tnamespace\r\n\t{\r\n\t}\r\n}\r\n"));
	CHECK(may("namespace a { void F() { } namespace { } }"));
	CHECK(may("namespace a { namespace [[maybe_unused]] { } }")); // an attribute: left to the pass
	// braces that do not balance
	CHECK(may("namespace a {\n#if X\nvoid F() {\n#else\nvoid G() {\n#endif\n}\n}"));

	CHECK(may("namespace a { namespace")); // the text ends after the keyword

	// ruled out
	CHECK_FALSE(may(""));
	CHECK_FALSE(may("int a;\n"));
	// already at file scope
	CHECK_FALSE(may("namespace\n{\nint a;\n}\nnamespace app\n{\nint b;\n}\n"));

	// after the named one closed
	CHECK_FALSE(may("namespace app\n{\nint b;\n}\nnamespace\n{\nint a;\n}\n"));

	CHECK_FALSE(may("using namespace app;\nnamespace\n{\nint a;\n}\n"));
	CHECK_FALSE(may("namespace app = other;\nnamespace\n{\n}\n"));
	CHECK_FALSE(may("namespace app { int my_namespace { }; }\n"));
	CHECK_FALSE(may("// namespace { }\nnamespace app { const char* s = \"namespace { }\"; }\n"));
	CHECK_FALSE(may("namespace app { int a; }\n"));
}

namespace
{
	// The non-comment rows of a baseline file of the tree.
	std::vector<std::string> BaselineRows(const TempTree& tree, const std::string& relative)
	{
		std::ifstream file(tree.m_Root / relative, std::ios::binary);
		std::vector<std::string> rows;

		for (std::string line; std::getline(file, line);)
		{
			if (!line.empty() && !line.starts_with("#"))
			{
				rows.push_back(line);
			}
		}

		return rows;
	}

	bool RunBaseline(
		const TempTree& tree,
		bool isInit,
		const std::vector<std::string>& only,
		prismlint::RunReport& report,
		std::string& error
	)
	{
		prismlint::TOMLValue document;

		if (!prismlint::ParseTOML(TREE_RULES, document, error) ||
			!prismlint::ValidateRules(document, tree.m_Root, false).empty())
		{
			return false;
		}

		prismlint::RunOptions options;
		options.m_Root = tree.m_Root;
		options.m_Only = only;
		options.m_UpdateBaseline = true;
		options.m_InitBaseline = isInit;

		return prismlint::RunLint(prismlint::BuildConfig(document), options, report, error);
	}

	std::string LongFunction(const std::string& name, int lines)
	{
		std::string text = "void " + name + "()\n{\n";

		for (int i = 2; i < lines; ++i)
		{
			text += "\tx();\n";
		}

		return text + "}\n";
	}
} // namespace

TEST_CASE("--update-baseline only shrinks, --init-baseline creates")
{
	TempTree tree;
	tree.Write("Source/UiPanel.cpp", "namespace Ui\n{\nstruct NodeId\n{\n};\n}\nint uiScale = 1;\n");

	tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"x\");\n}\n");
	tree.Write("Source/ThirdParty/IdThing.cpp", "struct UiVendor\n{\n};\n");
	prismlint::RunReport report;
	std::string error;

	// a missing baseline file is refused, and nothing is written
	CHECK_FALSE(RunBaseline(tree, false, { "acronyms" }, report, error));
	CHECK(Has(error, "pass --init-baseline"));
	CHECK_FALSE(fs::exists(tree.m_Root / "Tools"));

	// --init-baseline writes every current violation (not the camelCase local, not the ThirdParty file) and passes
	REQUIRE_MESSAGE(RunBaseline(tree, true, { "acronyms" }, report, error), error);
	CHECK(report.m_FailedRules == 0);
	CHECK
	(
		BaselineRows(tree, "Tools/AcronymBaseline.tsv") ==
		std::vector<std::string>{
			"Source/UiPanel.cpp\tfile\tUiPanel",
			"Source/UiPanel.cpp\ttype\tNodeId",
			"Source/UiPanel.cpp\ttype\tUi",
		}
	);

	// a new violation is never added by --update-baseline; a fixed one is dropped
	tree.Write("Source/GpuIdle.cpp", "void GpuIdle()\n{\n}\nstruct UiNew\n{\n};\n");
	fs::remove(tree.m_Root / "Source/UiPanel.cpp");
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "acronyms" }, report, error), error);
	CHECK(BaselineRows(tree, "Tools/AcronymBaseline.tsv").empty());
	CHECK(report.m_FailedRules == 1); // UiNew is a new violation: the update did not accept it
	CHECK(Has(report.m_Output, "Source/GpuIdle.cpp:4: type UiNew: write UI, not Ui"));

	// a baseline deleted by accident is not repopulated by --update-baseline
	fs::remove(tree.m_Root / "Tools/AcronymBaseline.tsv");
	CHECK_FALSE(RunBaseline(tree, false, { "acronyms" }, report, error));
	CHECK_FALSE(fs::exists(tree.m_Root / "Tools/AcronymBaseline.tsv"));

	// function_length: rows shrink with the function and never grow
	tree.Write("Source/Long.cpp", LongFunction("Long", 8));
	REQUIRE_MESSAGE(RunBaseline(tree, true, { "functions" }, report, error), error);
	CHECK(BaselineRows(tree, "Tools/FunctionLengthBaseline.tsv") == std::vector<std::string>{ "Source/Long.cpp\tLong\t8" });

	CHECK(report.m_FailedRules == 0);

	tree.Write("Source/Long.cpp", LongFunction("Long", 7));
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "functions" }, report, error), error);
	CHECK(BaselineRows(tree, "Tools/FunctionLengthBaseline.tsv") == std::vector<std::string>{ "Source/Long.cpp\tLong\t7" });

	tree.Write("Source/Long.cpp", LongFunction("Long", 9));
	tree.Write("Source/Other.cpp", LongFunction("Other", 9));
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "functions" }, report, error), error);
	CHECK(BaselineRows(tree, "Tools/FunctionLengthBaseline.tsv") == std::vector<std::string>{ "Source/Long.cpp\tLong\t7" });

	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "Source/Long.cpp:2: Long grew to 9 lines, its baseline allows 7: shrink it"));

	CHECK(Has(report.m_Output, "Source/Other.cpp:2: Other is 9 lines, over the 5-line limit: split it"));

	tree.Write("Source/Long.cpp", LongFunction("Long", 4));
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "functions" }, report, error), error);
	CHECK(BaselineRows(tree, "Tools/FunctionLengthBaseline.tsv").empty());

	// the baselines are rewritten from the whole tree only
	prismlint::TOMLValue document;
	REQUIRE(prismlint::ParseTOML(TREE_RULES, document, error));
	prismlint::RunOptions options;
	options.m_Root = tree.m_Root;
	options.m_UpdateBaseline = true;
	options.m_HasFileFilter = true;
	options.m_Files = { "Source/Log.cpp" };
	CHECK_FALSE(prismlint::RunLint(prismlint::BuildConfig(document), options, report, error));
	CHECK(Has(error, "cannot be combined with --file or --staged"));
}

namespace
{
	// The rules of a run that also judges nested_anonymous_namespaces, so .codeformat files take part in the cache identity.
	const std::string CACHE_RULES = std::string(TREE_RULES) +
		"[nested_anonymous_namespaces]\ndirs = [\"Source\"]\npass_name = \"move-anonymous-namespace\"\nmax_allowed = 5\n";

	// RunLint with the cache at <root>/cache.bin (an empty `cachePath` runs without a cache), configured by the rules text as
	// Main does (the hash of the config text is part of the cache identity).
	bool RunCached(
		const TempTree& tree,
		const std::string& rules,
		bool isCached,
		prismlint::RunReport& report,
		std::string& error,
		bool isDump = false
	)
	{
		prismlint::TOMLValue document;

		if (!prismlint::ParseTOML(rules, document, error))
		{
			return false;
		}

		error = prismlint::ValidateRules(document, tree.m_Root, false);

		if (!error.empty())
		{
			return false;
		}

		prismlint::LintConfig config = prismlint::BuildConfig(document);
		config.m_SourceHash = prismlint::HashBytes(rules);
		prismlint::RunOptions options;
		options.m_Root = tree.m_Root;
		options.m_IsDump = isDump;

		if (isCached)
		{
			options.m_CachePath = tree.m_Root / "Tools/Bin/.lint_cache.bin";
		}

		return prismlint::RunLint(config, options, report, error);
	}

	void WriteCachedTree(const TempTree& tree)
	{
		fs::create_directories(tree.m_Root / "Tools/Bin"); // the folder of the cache file
		tree.Write("Source/UiPanel.cpp", "namespace Ui\n{\nstruct NodeId\n{\n};\n}\nint uiScale = 1;\n");

		tree.Write("Source/Deep.cpp", "void Deep()\n{\nif (a) { if (b) { } }\n}\n");
		tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"x\");\n}\nstd::map<int, int> g;\n");
		tree.Write("Source/Long.cpp", LongFunction("Long", 9));
		tree.Write
		(
			"Source/Movable.cpp",
			"namespace app\n{\n\tnamespace\n\t{\n\t\tint X()\n\t\t{\n\t\t\treturn 0;\n\t\t}\n\t}\n}\n"
		);

		tree.Write("Source/ThirdParty/IdThing.cpp", "struct UiVendor\n{\n};\n");
		tree.Write
		(
			"Tools/AcronymBaseline.tsv",
			"# header\nSource/UiPanel.cpp\tfile\tUiPanel\nSource/UiPanel.cpp\ttype\tNodeId\nSource/UiPanel.cpp\ttype\tUi\n"
		);
	}

	fs::path CacheFile(const TempTree& tree)
	{
		return tree.m_Root / "Tools/Bin/.lint_cache.bin";
	}
} // namespace

TEST_CASE("header comment findings survive the cache")
{
	TempTree tree;
	WriteCachedTree(tree);
	tree.Write("Source/Header.cpp", "// header\r\nint x;\r\n");
	const std::string rules = CACHE_RULES +
		"[header_comment_spacing]\ndirs = [\"Source\"]\nsuffixes = [\".cpp\"]\n";
	prismlint::RunReport cold;
	prismlint::RunReport first;
	prismlint::RunReport warm;
	std::string error;
	REQUIRE_MESSAGE(RunCached(tree, rules, false, cold, error), error);
	REQUIRE_MESSAGE(RunCached(tree, rules, true, first, error), error);
	REQUIRE_MESSAGE(RunCached(tree, rules, true, warm, error), error);
	CHECK(Has(cold.m_Output, "Source/Header.cpp:1: add a blank line after the header comment"));
	CHECK(warm.m_Output == cold.m_Output);
	CHECK(warm.m_CacheMisses == 0);
	CHECK(warm.m_CacheHits > 0);
}

TEST_CASE("a warm cached run reports exactly like a run without the cache and opens no unchanged file")
{
	TempTree tree;
	WriteCachedTree(tree);
	prismlint::RunReport cold;
	prismlint::RunReport first;
	prismlint::RunReport warm;
	std::string error;

	// a tree without the cache's folder lints as before and gets no folder from the run
	TempTree bare;
	WriteCachedTree(bare);
	fs::remove(bare.m_Root / "Tools/Bin");
	REQUIRE_MESSAGE(RunCached(bare, CACHE_RULES, true, first, error), error);
	CHECK(first.m_IsCacheRead);
	CHECK_FALSE(first.m_IsCacheSaved);
	CHECK_FALSE(fs::exists(bare.m_Root / "Tools/Bin"));
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, false, cold, error), error);
	CHECK_FALSE(cold.m_IsCacheRead);
	CHECK(cold.m_CacheHits == 0);
	CHECK(cold.m_CacheMisses > 0);
	CHECK_FALSE(fs::exists(CacheFile(tree))); // no cache requested: none written

	// the first cached run reads every file and writes the cache
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, first, error), error);
	CHECK(first.m_IsCacheRead);
	CHECK(first.m_IsCacheSaved);
	CHECK(first.m_CacheHits == 0);
	CHECK(first.m_CacheMisses == cold.m_CacheMisses);
	CHECK(first.m_Output == cold.m_Output);
	REQUIRE(fs::exists(CacheFile(tree)));
	const auto writtenAt = fs::last_write_time(CacheFile(tree));
	const auto writtenSize = fs::file_size(CacheFile(tree));

	// the second one answers every file from the cache, writes nothing, and reports the same lines
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, warm, error), error);
	CHECK(warm.m_CacheHits == cold.m_CacheMisses);
	CHECK(warm.m_CacheMisses == 0);
	CHECK_FALSE(warm.m_IsCacheSaved);
	CHECK(warm.m_Output == cold.m_Output);
	CHECK(warm.m_FailedRules == cold.m_FailedRules);
	CHECK(warm.m_FileCount == cold.m_FileCount);
	CHECK(fs::last_write_time(CacheFile(tree)) == writtenAt);
	CHECK(fs::file_size(CacheFile(tree)) == writtenSize);

	// and so do the per-file rows of --dump (every extracted fact, not only the judged lines)
	prismlint::RunReport coldRows;
	prismlint::RunReport warmRows;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, false, coldRows, error, true), error);
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, warmRows, error, true), error);
	CHECK(warmRows.m_CacheMisses == 0);
	CHECK(warmRows.m_Output == coldRows.m_Output);
	CHECK(Has(warmRows.m_Output, "F\tSource/Long.cpp\tLong\t9\t"));
	CHECK(Has(warmRows.m_Output, "H\tSource/Log.cpp\t5\tmap\n"));
	CHECK(Has(warmRows.m_Output, "N\tSource/Movable.cpp\n"));
}

TEST_CASE("a changed file is read again and its new violation is caught at once")
{
	TempTree tree;
	WriteCachedTree(tree);
	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	const std::size_t analysed = report.m_CacheMisses;

	// new contents (a longer file): only this file misses
	tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"x\");\n\tprintf(\"y\");\n}\n");
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheMisses == 1);
	CHECK(report.m_CacheHits == analysed - 1);
	CHECK(report.m_IsCacheSaved);
	CHECK(Has(report.m_Output, "Source/Log.cpp:4: printf: use the log layer"));
	prismlint::RunReport reference;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, false, reference, error), error);
	CHECK(report.m_Output == reference.m_Output);

	// the same size but a new modification time is a change too
	const fs::path path = tree.m_Root / "Source/Deep.cpp";
	const auto before = fs::last_write_time(path);
	std::ofstream(path, std::ios::binary) << "void Deep()\n{\nif (a) { if (b) { if (c) { } } }\n}\n";
	fs::last_write_time(path, before + std::chrono::hours(1));
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheMisses == 1);
	CHECK(Has(report.m_Output, "Deep nests control flow 3 deep"));

	// the cache of that run holds the new facts: the next one is warm again and still reports it
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheMisses == 0);
	CHECK(Has(report.m_Output, "Deep nests control flow 3 deep"));

	// a file that is gone leaves the cache (it is rewritten), a new one is read
	fs::remove(tree.m_Root / "Source/Long.cpp");
	tree.Write("Source/Fresh.cpp", "void Fresh()\n{\n}\n");
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheMisses == 1);
	CHECK(report.m_IsCacheSaved);
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheMisses == 0);
	CHECK_FALSE(report.m_IsCacheSaved);
	CHECK(report.m_CacheHits == analysed); // Long.cpp left, Fresh.cpp came
}

TEST_CASE("a changed LintRules.toml or .codeformat drops the whole cache")
{
	TempTree tree;
	WriteCachedTree(tree);
	tree.Write("Source/.codeformat", "Version: 1\n");
	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	const std::size_t analysed = report.m_CacheMisses;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	REQUIRE(report.m_CacheHits == analysed);

	// any change of the rules (even one that no file depends on) is a different identity
	std::string changed = CACHE_RULES;
	changed.replace(changed.find("max_lines = 5"), 13, "max_lines = 6");
	REQUIRE_MESSAGE(RunCached(tree, changed, true, report, error), error);
	CHECK(report.m_CacheHits == 0);
	CHECK(report.m_CacheMisses == analysed);
	CHECK(report.m_IsCacheSaved);
	REQUIRE_MESSAGE(RunCached(tree, changed, true, report, error), error);
	CHECK(report.m_CacheHits == analysed);

	// a .codeformat edit (its Exclude list decides which files the pass looks at) too
	tree.Write("Source/.codeformat", "Version: 1\nExclude: [ \"Golden\" ]\n");
	REQUIRE_MESSAGE(RunCached(tree, changed, true, report, error), error);
	CHECK(report.m_CacheHits == 0);
	CHECK(report.m_CacheMisses >= analysed);
	REQUIRE_MESSAGE(RunCached(tree, changed, true, report, error), error);
	CHECK(report.m_CacheMisses == 0);

	// so does a .codeformat that appears above the scanned folders
	tree.Write(".codeformat", "Version: 1\n");
	REQUIRE_MESSAGE(RunCached(tree, changed, true, report, error), error);
	CHECK(report.m_CacheHits == 0);
}

TEST_CASE("the cache is used only where its findings stand for the run, and a damaged one is ignored")
{
	TempTree tree;
	WriteCachedTree(tree);
	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	const std::size_t analysed = report.m_CacheMisses;
	const auto rulesDocument = [&](prismlint::RunOptions& options) -> prismlint::LintConfig
	{
		prismlint::TOMLValue document;
		REQUIRE(prismlint::ParseTOML(CACHE_RULES, document, error));
		options.m_Root = tree.m_Root;
		options.m_CachePath = CacheFile(tree);
		prismlint::LintConfig config = prismlint::BuildConfig(document);
		config.m_SourceHash = prismlint::HashBytes(CACHE_RULES);

		return config;
	};

	// --only reads other findings than the full run's records hold: no cache, and the file is left alone
	const auto writtenAt = fs::last_write_time(CacheFile(tree));
	prismlint::RunOptions options;
	prismlint::LintConfig config = rulesDocument(options);
	options.m_Only = { "nesting" };
	REQUIRE_MESSAGE(prismlint::RunLint(config, options, report, error), error);
	CHECK_FALSE(report.m_IsCacheRead);
	CHECK(fs::last_write_time(CacheFile(tree)) == writtenAt);

	// --file reads the cache (its file is not opened) and never rewrites it
	prismlint::RunOptions limited;
	config = rulesDocument(limited);
	limited.m_HasFileFilter = true;
	limited.m_Files = { "Source/Log.cpp" };
	REQUIRE_MESSAGE(prismlint::RunLint(config, limited, report, error), error);
	CHECK(report.m_IsCacheRead);
	CHECK(report.m_CacheMisses == 0);
	CHECK(report.m_CacheHits > 0);
	CHECK_FALSE(report.m_IsCacheSaved);
	tree.Write("Source/Log.cpp", "void Log()\n{\n\tprintf(\"x\");\n\tprintf(\"y\");\n}\n");
	REQUIRE_MESSAGE(prismlint::RunLint(config, limited, report, error), error);
	CHECK(report.m_CacheMisses == 1); // the changed file is read, still not stored
	CHECK(Has(report.m_Output, "Source/Log.cpp:4: printf: use the log layer"));
	CHECK(fs::last_write_time(CacheFile(tree)) == writtenAt);

	// a truncated or foreign cache file is no cache: every file is read, the report is the same
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	prismlint::RunReport reference;
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, false, reference, error), error);
	fs::resize_file(CacheFile(tree), fs::file_size(CacheFile(tree)) / 2);
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheHits == 0);
	CHECK(report.m_CacheMisses == analysed);
	CHECK(report.m_Output == reference.m_Output);
	std::ofstream(CacheFile(tree), std::ios::binary) << "not a cache";
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheHits == 0);
	CHECK(report.m_Output == reference.m_Output);
	REQUIRE_MESSAGE(RunCached(tree, CACHE_RULES, true, report, error), error);
	CHECK(report.m_CacheHits == analysed); // repaired by the run before
}

TEST_CASE("a file whose name is outside the ANSI code page is read")
{
	TempTree tree;
	tree.Write("Source/Plain.cpp", "void Plain()\n{\n}\n");
	const fs::path unicode = tree.m_Root / fs::path(u8"Source/Über中文.cpp");
	std::ofstream(unicode, std::ios::binary) << "void Wide()\n{\n\tprintf(\"x\");\n\tprintf(\"y\");\n}\n";
	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunCached(tree, std::string(TREE_RULES), false, report, error), error);
	CHECK(Has(report.m_Output, "functions: 2 in 2 files"));
	CHECK(Has(report.m_Output, "printf: use the log layer"));
	CHECK(Has(report.m_Output, "no-printf: 2 matches"));
}

TEST_CASE("--update-baseline keeps the baseline's header and line endings and rewrites only when a row changed")
{
	TempTree tree;
	tree.Write("Source/Long.cpp", LongFunction("Long", 9));
	tree.Write("Source/Longer.cpp", LongFunction("Longer", 8));
	const std::string header = "# my own header\r\n# second line\r\n";
	tree.Write("Tools/FunctionLengthBaseline.tsv", header + "Source/Long.cpp\tLong\t9\r\nSource/Longer.cpp\tLonger\t8\r\n");

	const fs::path baseline = tree.m_Root / "Tools/FunctionLengthBaseline.tsv";
	const auto readAll = [&]
	{
		std::ifstream in(baseline, std::ios::binary);

		return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	};

	prismlint::RunReport report;
	std::string error;

	// nothing shrank: the file is not touched, not even re-saved with the same bytes
	const auto oldTime = fs::last_write_time(baseline) - std::chrono::hours(5);
	fs::last_write_time(baseline, oldTime);
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "functions" }, report, error), error);
	CHECK(fs::last_write_time(baseline) == oldTime);

	// a function shrank: its row changes, the header and CR LF stay
	tree.Write("Source/Longer.cpp", LongFunction("Longer", 7));
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "functions" }, report, error), error);
	CHECK(readAll() == header + "Source/Long.cpp\tLong\t9\r\nSource/Longer.cpp\tLonger\t7\r\n");

	// a function that now fits: its row goes, the header stays (LF file: LF rows)
	tree.Write("Tools/FunctionLengthBaseline.tsv", "# kept\nSource/Long.cpp\tLong\t9\nSource/Longer.cpp\tLonger\t7\n");

	tree.Write("Source/Longer.cpp", LongFunction("Longer", 4));
	REQUIRE_MESSAGE(RunBaseline(tree, false, { "functions" }, report, error), error);
	CHECK(readAll() == "# kept\nSource/Long.cpp\tLong\t9\n");

	// a baseline that is missing is never created by --update-baseline: only --init-baseline creates one
	fs::remove(baseline);
	CHECK_FALSE(RunBaseline(tree, false, { "functions" }, report, error));
	CHECK(Has(error, "--init-baseline"));
	CHECK_FALSE(fs::exists(baseline));
	REQUIRE_MESSAGE(RunBaseline(tree, true, { "functions" }, report, error), error);
	CHECK(fs::exists(baseline));
}

TEST_CASE("nested_anonymous_namespaces counts a block inside a namespace with an inline specifier after ::")
{
	TempTree tree;
	tree.Write("Source/Inline.cpp", "namespace a::inline b\n{\n\tnamespace\n\t{\n\t\tint x;\n\t}\n}\n");

	const std::string rules =
		"[nested_anonymous_namespaces]\ndirs = [\"Source\"]\npass_name = \"move-anonymous-namespace\"\nmax_allowed = 0\n";

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "anonymous namespaces: 1 .cpp files have one inside a named namespace"));
}

TEST_CASE("no_std_node_containers flags production Source/ and exempts Tests, Bench, ThirdParty")
{
	TempTree tree;
	tree.Write
	(
		"Source/Mod/Prod.cpp",
		"// std::unordered_map<int, int> in comment\n"
		"const char* text = \"std::map<int, int>\";\n"
		"std::unordered_map<int, int> a;\n"
		"std::map<int, int> b;\n"
		"std::set<int> c;\n"
		"std::list<int> d;\n"
		"core::StdUnorderedMap<int, int> e;\n"
		"std::multimap<int, int> f;\n"
		"std::unordered_set<int> g;\n"
	);

	tree.Write("Source/Mod/Tests/Unit.cpp", "std::unordered_map<int, int> ok;\n");
	tree.Write("Source/Mod/Bench/Micro.cpp", "std::map<int, int> ok;\n");
	tree.Write("Source/ThirdParty/Vendor.h", "std::set<int> ok;\nstd::list<int> ok2;\n");

	const std::string rules =
		"[[regex_rules]]\n"
		"id = \"no_std_node_containers\"\n"
		"dirs = [\"Source\"]\n"
		"suffixes = [\".h\", \".hpp\", \".cpp\", \".inl\"]\n"
		"exempt_parts = [\"Tests\", \"Bench\", \"ThirdParty\", \"thirdparty\"]\n"
		"pattern = '\\b(?:std::(?:unordered_map|unordered_multimap|unordered_set|unordered_multiset|map|multimap|set|multiset|list|forward_list)|(?:core::)?StdUnorderedMap)\\s*<'\n"
		"message = \"node-based std container in production Source/\"\n"
		"max_uses = 0\n";

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:3:"));
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:4:"));
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:5:"));
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:6:"));
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:7:"));
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:8:"));
	CHECK(Has(report.m_Output, "Source/Mod/Prod.cpp:9:"));
	CHECK_FALSE(Has(report.m_Output, "Prod.cpp:1:"));
	CHECK_FALSE(Has(report.m_Output, "Prod.cpp:2:"));
	CHECK_FALSE(Has(report.m_Output, "Unit.cpp"));
	CHECK_FALSE(Has(report.m_Output, "Micro.cpp"));
	CHECK_FALSE(Has(report.m_Output, "Vendor.h"));
}

TEST_CASE("no_title_case_sdl_msdf flags Sdl and Msdf everywhere, comments included, and accepts SDL and MSDF")
{
	TempTree tree;
	tree.Write
	(
		"Source/Mod/Names.cpp",
		"void SDLTextureUpload();\n"
		"void SdlTextureUpload();\n"
		"// MsdfText in a comment\n"
		"u32 m_MsdfRegular = 0;\n"
		"const char* entry = \"PSMSDFText\";\n"
		"const char* old = \"PSMsdfTextSdl\";\n"
	);

	tree.Write("Source/ThirdParty/Vendor.h", "Sdl Msdf\n");

	const std::string rules = "[[regex_rules]]\n"
							  "id = \"no_title_case_sdl_msdf\"\n"
							  "dirs = [\"Source\"]\n"
							  "suffixes = [\".h\", \".cpp\"]\n"
							  "exempt_parts = [\"ThirdParty\"]\n"
							  "pattern = '(?:Sdl|Msdf)'\n"
							  "message = \"write SDL / MSDF in capitals\"\n"
							  "code_only = false\n"
							  "max_uses = 0\n";

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 1);
	CHECK_FALSE(Has(report.m_Output, "Names.cpp:1:"));
	CHECK(Has(report.m_Output, "Names.cpp:2:"));
	CHECK(Has(report.m_Output, "Names.cpp:3:"));
	CHECK(Has(report.m_Output, "Names.cpp:4:"));
	CHECK_FALSE(Has(report.m_Output, "Names.cpp:5:"));
	CHECK(Has(report.m_Output, "Names.cpp:6:"));
	CHECK_FALSE(Has(report.m_Output, "Vendor.h"));
}

// A first_line rule requires the first line of every file in its folders to be the line with its own path.
TEST_CASE("a first_line rule wants the path comment first, after a shebang when there is one, and flags the rest")
{
	TempTree tree;
	tree.Write("Source/Mod/Good.cpp", "// Source/Mod/Good.cpp\n\n#include <a>\n");
	tree.Write("Source/Mod/WrongPath.cpp", "// Source/Mod/Other.cpp\n#include <a>\n");
	tree.Write("Source/Mod/Missing.h", "#pragma once\n");
	tree.Write("Source/Mod/Extra.h", "// Source/Mod/Extra.h - and more\n");
	tree.Write("Source/Mod/Empty.cpp", "");
	tree.Write("Source/Mod/Skipped.cpp", "// not checked\n");
	tree.Write("Tools/Run.py", "#!/usr/bin/env python3\n# Tools/Run.py\nprint(1)\n");
	tree.Write("Tools/BadRun.py", "#!/usr/bin/env python3\nprint(1)\n");

	const std::string rules = "[[regex_rules]]\n"
							  "id = \"path_header_cpp\"\n"
							  "dirs = [\"Source\"]\n"
							  "suffixes = [\".h\", \".cpp\"]\n"
							  "exempt_parts = [\"Skipped.cpp\"]\n"
							  "first_line = \"// {path}\"\n"
							  "message = \"the first line is the path\"\n"
							  "max_uses = 0\n"
							  "[[regex_rules]]\n"
							  "id = \"path_header_py\"\n"
							  "dirs = [\"Tools\"]\n"
							  "suffixes = [\".py\"]\n"
							  "first_line = \"# {path}\"\n"
							  "message = \"the first line is the path\"\n"
							  "max_uses = 0\n";

	prismlint::RunReport report;
	std::string error;
	REQUIRE_MESSAGE(RunTree(tree, rules, {}, report, error), error);
	CHECK(report.m_FailedRules == 2);
	CHECK_FALSE(Has(report.m_Output, "Good.cpp:"));
	CHECK(Has(report.m_Output, "Source/Mod/WrongPath.cpp:1:"));
	CHECK(Has(report.m_Output, "Source/Mod/Missing.h:1:"));
	CHECK(Has(report.m_Output, "Source/Mod/Extra.h:1:"));
	CHECK(Has(report.m_Output, "Source/Mod/Empty.cpp:1:"));
	CHECK_FALSE(Has(report.m_Output, "Skipped.cpp"));
	CHECK_FALSE(Has(report.m_Output, "Tools/Run.py"));
	CHECK(Has(report.m_Output, "Tools/BadRun.py:2:"));
}

TEST_CASE("a regex rule with neither pattern nor first_line is a configuration error")
{
	TempTree tree;
	tree.Write("Source/Mod/A.cpp", "int a;\n");

	const std::string rules = "[[regex_rules]]\n"
							  "id = \"nothing\"\n"
							  "dirs = [\"Source\"]\n"
							  "message = \"m\"\n";

	prismlint::RunReport report;
	std::string error;
	CHECK_FALSE(RunTree(tree, rules, {}, report, error));
	CHECK(Has(error, "needs exactly one non-empty pattern or first_line"));
}

TEST_CASE("a regex rule with an empty first_line, or with both a pattern and a first_line, is a configuration error")
{
	TempTree tree;
	tree.Write("Source/Mod/A.cpp", "int a;\n");

	prismlint::RunReport report;
	std::string error;
	const std::string emptyLine = "[[regex_rules]]\nid = \"e\"\ndirs = [\"Source\"]\nfirst_line = \"\"\nmessage = \"m\"\n";
	CHECK_FALSE(RunTree(tree, emptyLine, {}, report, error));
	CHECK(Has(error, "needs exactly one non-empty pattern or first_line"));

	const std::string both =
		"[[regex_rules]]\nid = \"b\"\ndirs = [\"Source\"]\npattern = 'x'\nfirst_line = \"// {path}\"\nmessage = \"m\"\n";
	CHECK_FALSE(RunTree(tree, both, {}, report, error));
	CHECK(Has(error, "needs exactly one non-empty pattern or first_line"));
}

TEST_CASE("compound conditions use the balanced condition only and recognize call syntax")
{
	const std::pair<std::string_view, std::size_t> cases[] =
	{
		{ "if (ready) log(a || b);", 0 },
		{ "if (ready && check<int>()) {}", 1 },
		{ "if (ready && (*fn)()) {}", 1 },
		{ "while (ready || check()) tick();", 1 },
		{ "do {} while (ready && check());", 1 },
		{ "if constexpr (ready && check<T>()) {}", 1 },
		{ "if (ready && ns::check<A<B>>()) {}", 1 },
		{ "if (check<T&&>()) {}", 0 },
		{ "if (ready && check<T&&>()) {}", 1 },
		{ "if (check<(a && b)>()) {}", 1 },
		{ "if (ready && obj.template check<T>()) {}", 1 },
		{ "if (ready && table[index]()) {}", 1 },
		{ "if (ready && (obj.*method)()) {}", 1 },
		{ "if (ready && make()()) {}", 1 },
		{ "if (ready && [] { return true; }()) {}", 1 },
		{ "if (ready && []() { return true; }()) {}", 1 },
		{ "if (ready && []() { return true; }) {}", 0 },
		{ "if (ready && check<decltype([] {})>()) {}", 1 },
		{ "if (ready && check(Value{1, 2})) {}", 1 },
		{ "if (check(a || b)) {}", 1 },
		{ "if (a || b ? check() : c) {}", 1 },
		{ "if ((a || b) && !c.member) log();", 0 },
		{ "if (a && (b > c)) {}", 0 },
		{ "if (a && b) check(); else log(c || d);", 0 },
		{ "if (check()) log(a || b);", 0 },
		{ "if (ready) if (check()) log(a || b);", 0 },
		{ "if (ready && check()) if (other || check()) {}", 2 },
		{ "if (auto x = check(a || b); ready) {}", 0 },
		{ "if (auto x = check(); ready && x) {}", 0 },
		{ "if (auto x = value; ready && check(x)) {}", 1 },
		{ "if (a && sizeof(b)) {}", 0 },
		{ "if (a && alignof(T)) {}", 0 },
		{ "if (a && decltype(b)(x)) {}", 0 },
		{ "if (a && static_cast<bool>(b)) {}", 0 },
		{ "if (a && reinterpret_cast<T*>(b)) {}", 0 },
		{ "if (a && const_cast<T*>(b)) {}", 0 },
		{ "if (a && dynamic_cast<T*>(b)) {}", 0 },
		{ "if (a && (bool)(b)) {}", 0 },
		{ "if (a && CORE_READY(b) && MARK_READY(c)) {}", 0 },
		{ "if (a && CORE_READY(check())) {}", 1 },
		{ "if (a && static_cast<bool>(check())) {}", 1 },
		{ "if (a /* check() || */ && b) {}", 0 },
		{ "if (a // check() ||\n && b) {}", 0 },
		{ "if (a && check /* comment */ <int> /* comment */ ()) {}", 1 },
		{ "if (ready\r\n &&\r\n check()) {}", 1 },
		{ "const char* s = \"if (a && check())\";", 0 },
		{ "auto s = R\"tag(if (a && check()))tag\";", 0 },
		{ "if (a && '\\'' == c) {}", 0 },
		{ "#define BAD if (a && check())\n", 0 },
		{ "#define BAD \\\n if (a && check())\n", 0 },
		{ "#if ENABLED\nif (a && check()) {}\n#else\nif (b || check()) {}\n#endif", 2 },
	};

	for (const auto& [code, expected] : cases)
	{
		CAPTURE(code);
		const auto found = prismlint::FindCompoundExpressions(Prepare(code));
		CHECK(found.m_Conditions.size() == expected);
	}
}

TEST_CASE("compound returns end at their own statement and include nested argument joins")
{
	const std::pair<std::string_view, std::size_t> cases[] =
	{
		{ "return a() && b;", 1 },
		{ "return any(v, [](int x) { return x > 0 && x < 9; });", 0 },
		{ "return ready && any(v, [](int x) { return x > 0; });", 1 },
		{ "return ready && check<int>();", 1 },
		{ "return check<T&&>();", 0 },
		{ "return ready && (*fn)();", 1 },
		{ "return Foo(a && b);", 1 },
		{ "return a && b ? Foo() : x;", 1 },
		{ "return Foo{a && check()};", 1 },
		{ "return a && Foo(Value{1, 2});", 1 },
		{ "return a\n ||\n Foo();", 1 },
		{ "return a && b; Foo();", 0 },
		{ "return Foo(); log(a || b);", 0 },
		{ "return a; if (b && Foo()) {}", 0 },
		{ "return a && sizeof(b);", 0 },
		{ "return a && static_cast<bool>(b);", 0 },
		{ "return CORE_OK(a && b);", 0 },
		{ "return a && MARK_OK(b);", 0 },
		{ "return \"Foo() && b\";", 0 },
		{ "return R\"(Foo() && b)\";", 0 },
		{ "return a /* && Foo() */;", 0 },
		{ "#define BAD return a && Foo();\n", 0 },
		{ "return a && [] { int x = 1; return check(); }();", 1 },
		{ "return a && []() { return true; };", 0 },
		{ "return [] { return a && Foo(); };", 1 }, // the inner return only: a lambda body is not the outer value
	};

	for (const auto& [code, expected] : cases)
	{
		CAPTURE(code);
		const auto found = prismlint::FindCompoundExpressions(Prepare(code));
		CHECK(found.m_Returns.size() == expected);
	}
}

TEST_CASE("compound expression lines retain their keyword offsets")
{
	const auto found =
		prismlint::FindCompoundExpressions(Prepare("// heading\r\nif (a\r\n && check()) {}\r\nreturn a\r\n || check();\r\n"));

	CHECK(found.m_Conditions == std::vector<u32>{ 2 });
	CHECK(found.m_Returns == std::vector<u32>{ 4 });
}

TEST_CASE("compound scanners use policy selection, exemptions and shrinking caps")
{
	TempTree tree;
	tree.Write("Source/A.cpp", "if (ready && check<int>()) {}\nreturn a && (*fn)();\n");
	tree.Write("Source/Tests/Skip.cpp", "if (a && check()) {}\nreturn a && check();\n");
	tree.Write("Source/Skip.txt", "if (a && check()) {}\nreturn a && check();\n");
	const std::string condition =
		"[[regex_rules]]\nid = 'compound_condition'\nscanner = 'compound_condition'\n"
		"dirs = ['Source']\nsuffixes = ['.cpp']\nexempt_parts = ['Tests']\nmessage = 'name the call'\n";
	const std::string returns =
		"[[regex_rules]]\nid = 'compound_return'\nscanner = 'compound_return'\n"
		"dirs = ['Source']\nsuffixes = ['.cpp']\nexempt_parts = ['Tests']\nmessage = 'name the return call'\n";
	prismlint::RunReport report;
	std::string error;
	REQUIRE(RunTree(tree, condition + returns, {}, report, error));
	CHECK(report.m_FailedRules == 2);
	CHECK(Has(report.m_Output, "Source/A.cpp:1: name the call"));
	CHECK(Has(report.m_Output, "Source/A.cpp:2: name the return call"));
	CHECK_FALSE(Has(report.m_Output, "Skip"));
	REQUIRE(RunTree(tree, condition + "max_uses = 1\n" + returns + "max_uses = 2\n", {}, report, error));
	CHECK(report.m_FailedRules == 0);
	CHECK(Has(report.m_Output, "compound_return: 1 matches now: lower its max_uses from 2"));
	REQUIRE(RunTree(tree, condition + returns, { "compound_condition" }, report, error));
	CHECK(report.m_FailedRules == 1);
	CHECK_FALSE(Has(report.m_Output, "compound_return"));
	REQUIRE(RunTree(tree, condition + "enabled = false\n" + returns, {}, report, error));
	CHECK_FALSE(Has(report.m_Output, "compound_condition"));
}

TEST_CASE("scanner policy names and exclusive matcher configuration are checked")
{
	const std::string rule = "[[regex_rules]]\nid = 'c'\ndirs = ['Source']\nmessage = 'm'\n";
	CHECK(Problem(rule + "scanner = 'compound_condition'\n").empty());
	CHECK(Problem(rule + "scanner = 'compound_return'\n").empty());
	CHECK(Has(Problem(rule + "scanner = 'unknown'\n"), "unknown scanner"));
	CHECK(Has(Problem(rule + "scanner = ''\n"), "needs exactly one"));
	CHECK(Has(Problem(rule + "scanner = 'compound_condition'\npattern = 'x'\n"), "needs exactly one"));
	CHECK(Has(Problem(rule + "scanner = 'compound_condition'\nfirst_line = 'x'\n"), "needs exactly one"));
}

TEST_CASE("compound scanner findings survive the shared policy cache")
{
	TempTree tree;
	fs::create_directories(tree.m_Root / "Tools/Bin");
	tree.Write("Source/A.cpp", "if (ready && check<int>()) {}\nreturn a && (*fn)();\n");
	const std::string rules =
		"[[regex_rules]]\nid = 'compound_condition'\nscanner = 'compound_condition'\ndirs = ['Source']\nmessage = 'c'\n"
		"[[regex_rules]]\nid = 'compound_return'\nscanner = 'compound_return'\ndirs = ['Source']\nmessage = 'r'\n";
	prismlint::RunReport cold;
	prismlint::RunReport first;
	prismlint::RunReport warm;
	std::string error;
	REQUIRE_MESSAGE(RunCached(tree, rules, false, cold, error), error);
	REQUIRE_MESSAGE(RunCached(tree, rules, true, first, error), error);
	REQUIRE_MESSAGE(RunCached(tree, rules, true, warm, error), error);
	CHECK(cold.m_FailedRules == 2);
	CHECK(first.m_Output == cold.m_Output);
	CHECK(warm.m_Output == cold.m_Output);
	CHECK(warm.m_CacheHits == 1);
	CHECK(warm.m_CacheMisses == 0);
}

TEST_CASE("compound scanning handles deep nested ranges without recursion")
{
	constexpr std::size_t NESTING_COUNT = 2048;
	std::string code;

	for (std::size_t i = 0; i < NESTING_COUNT; ++i)
	{
		code += "if (a && [] { ";
	}

	code += "return true;";

	for (std::size_t i = 0; i < NESTING_COUNT; ++i)
	{
		code += " }()) {}";
	}

	const auto found = prismlint::FindCompoundExpressions(Prepare(code));
	CHECK(found.m_Conditions.size() == NESTING_COUNT);
}
