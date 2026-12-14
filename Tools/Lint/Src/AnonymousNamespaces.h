// Tools/Lint/Src/AnonymousNamespaces.h
// The anonymous_namespaces rule: which .cpp files hold an anonymous namespace inside a named one ([namespace.anonymous] of
// Docs/Style). The judgement is codeformat's own move-anonymous-namespace pass, linked in (codeformat_core) and run in check
// mode on each file's bytes, so prismlab_lint lists exactly the files `codeformat --check --passes=<pass_name>` lists for
// Tools/lint.py: a block that the pass leaves in place (a preprocessor line between it and the outer namespace, or a name
// it looks up that the named namespace declared before it) is not counted by either.

#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "CodeFormat.h"

namespace prismlint
{
	// The `Exclude:` of one .codeformat (a list, or one folder written without brackets) and the folder it lies in.
	struct ConfigExcludes
	{
		std::filesystem::path m_Folder;
		std::vector<std::string> m_Exclude;
		std::string m_Error; // set when the file does not parse
	};

	// The codeformat options of one run: only the rule's pass on, and the .codeformat of each file (the nearest one in its
	// folder or above, as codeformat finds it) read on first use. codeformat leaves a file below an `Exclude:` segment of its
	// .codeformat untouched, so it never lists it. Safe to use from several threads.
	struct AnonymousNamespaceCheck
	{
		codeformat::FormatOptions m_Options;
		std::filesystem::path m_Root;
		mutable std::mutex m_Mutex;
		// by config file; "" = none
		mutable std::map<std::filesystem::path, std::shared_ptr<const ConfigExcludes>> m_Configs;
	};

	// Turns on only the pass named `passName` and remembers `root`, which relative paths are taken from.
	// False with `error` set for an unknown pass.
	bool PrepareAnonymousNamespaceCheck
	(
		const std::filesystem::path& root,
		const std::string& passName,
		AnonymousNamespaceCheck& check,
		std::string& error
	);

	// True when the pass would move an anonymous namespace of `bytes` (the file as stored, line endings untouched), that is
	// when codeformat --check would list the file. `relativePath` (forward slashes, from the root) finds the .codeformat and
	// decides `Exclude:`. False with `error` set when that .codeformat does not parse (`isMovable` is then false).
	bool HasMovableAnonymousNamespace
	(
		const AnonymousNamespaceCheck& check,
		std::string_view relativePath,
		std::string_view bytes,
		bool& isMovable,
		std::string& error
	);
} // namespace prismlint
