// Tools/Lint/Src/CppHeads.h
// Judgements on the text before a `{` or a `;` of blanked C++ code: does it open a function (and which), a scope (namespace,
// class-like type, extern block), or a control-flow block. Ports of classify_head, declared_function and is_control_head of
// Tools/lint.py; each Python regular expression is a small hand-written matcher with the same backtracking result.

#pragma once

#include <string>
#include <string_view>

namespace prismlint
{
	enum class HeadKind : unsigned char
	{
		Other, // an initializer, a statement, a macro call
		Function, // a function body follows; the name is its qualified name as written
		Scope, // a namespace, a class-like type or an extern block; the name is the type's name or empty
	};

	struct HeadClass
	{
		HeadKind m_Kind = HeadKind::Other;
		std::string m_Name;
	};

	// What the text before a `{` opens.
	HeadClass ClassifyHead(std::string_view head);

	// The name a body-less function declaration (the text before its `;`) declares, or "" when it is something else.
	std::string DeclaredFunction(std::string_view head);

	// True when the text between the previous statement and a `{` opens an if / else / for / while / do / switch block.
	bool IsControlHead(std::string_view head);

	// " ".join(text.split()): runs of whitespace become one space, none at either end.
	std::string CollapseSpaces(std::string_view text);

	// Index of the bracket closing the one at `start` in text[start, stop), or stop - 1 when it never closes.
	std::size_t MatchingClose
	(
		std::string_view text,
		std::size_t start,
		std::size_t stop,
		char open,
		char close
	);
} // namespace prismlint
