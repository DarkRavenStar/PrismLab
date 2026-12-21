// Tools/Lint/Src/CppRules.h
// The per-file findings of the lint rules, computed from one SourceFile and independent of every other file (so the engine
// runs them in parallel): function bodies and body-less declarations (scan_cpp), the control-flow nesting and the local types
// of a body, banned container uses, and acronym findings. Ports of the functions of the same names in Tools/Lint.py.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "CppText.h"
#include "ToolTypes.h"

namespace prismlint
{
	// A function body: its qualified name and the offsets of its `{` and matching `}` in SourceFile::m_Stripped.
	struct FunctionDefinition
	{
		std::string m_Name;
		u32 m_Open = 0;
		u32 m_Close = 0;
	};

	// A body-less function declaration (`void F();`, `virtual F() = 0;`) and its line.
	struct FunctionDeclaration
	{
		std::string m_Name;
		u32 m_Line = 0;
	};

	// The deepest control-flow nesting of a body and the line offset (from the body's first line) where it is reached.
	struct Nesting
	{
		u32 m_Depth = 0;
		u32 m_LineOffset = 0;
	};

	// One use of a banned container: its name (map, mutex, ...) and line.
	struct ContainerUse
	{
		std::string m_Name;
		u32 m_Line = 0;
	};

	// One PascalCase name that spells a preferred acronym in title case.
	struct AcronymFinding
	{
		std::string m_Entity; // file, type or function
		std::string m_Name;
		u32 m_Line = 0;
		std::string m_Problem; // "write UI, not Ui"
	};

	// Every function body and declaration of a prepared file (needsStructure), walking braces through namespaces, types and
	// extern blocks, never into function bodies. Member names carry their class: Type::Function.
	void ScanFunctions
	(
		const SourceFile& file,
		std::vector<FunctionDefinition>& definitions,
		std::vector<FunctionDeclaration>& declarations
	);

	// The deepest if / else / for / while / do / switch nesting inside a body.
	Nesting ControlNesting(const SourceFile& file, const FunctionDefinition& function);

	// The names of the struct / class / union types defined inside a body ("(unnamed)" for an anonymous one; enums are fine).
	std::vector<std::string> LocalTypeNames(const SourceFile& file, const FunctionDefinition& function);

	// The uses of `std::<banned>` in the blanked code (SourceFile::m_Code), in order.
	std::vector<ContainerUse> FindContainerUses(const SourceFile& file, const std::vector<std::string>& banned);

	struct CompoundExpressions
	{
		std::vector<u32> m_Conditions;
		std::vector<u32> m_Returns;
	};

	// Balanced expression ranges in m_Stripped; both policies share one token scan.
	CompoundExpressions FindCompoundExpressions(const SourceFile& file);

	// "write UI, not Ui" when a PascalCase name spells a preferred acronym in title case, else "".
	std::string AcronymProblem(std::string_view name, const std::vector<std::string>& preferred);

	// The file part of an acronym check: the PascalCase stem of `relative` (the text before its first '.').
	std::string FileStem(std::string_view relative);

	// Path.suffix of Python: the last ".ext" of the file name, "" for none or for a name like ".gitignore".
	std::string_view FileSuffix(std::string_view relative);

	// The type, namespace and alias declarations of a prepared file (needsStructure), each as (offset, name), sorted.
	struct NamedDeclaration
	{
		std::size_t m_Offset = 0;
		std::string m_Name;
	};

	std::vector<NamedDeclaration> FindTypeDeclarations(const SourceFile& file);
} // namespace prismlint
