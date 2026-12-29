// Tools/Lint/Src/AnonymousNamespaces.h
// The nested_anonymous_namespaces rule: which .cpp files hold an anonymous namespace inside a named one.
//
// How it works:
//   - The rule is [namespace.anonymous] of Docs/Style.
//   - codeformat's own move-anonymous-namespace pass decides it.
//   - The pass is linked in (codeformat_core) and run in check mode on each file's bytes.
//   - So PrismLabLint lists the same files as `codeformat --check --passes=move-anonymous-namespace`.
//
// Not counted: a block that the pass leaves in place.
//   - A preprocessor line is between it and the outer namespace.
//   - Or it looks up a name that the named namespace declared before it.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "CodeFormat.h"
#include "ToolTypes.h"

namespace prismlint
{
	// The `Exclude:` of one .codeformat (a list, or one folder written without brackets) and the folder it lies in.
	struct ConfigExcludes
	{
		std::filesystem::path m_Folder;
		// the folder below the root as a forward-slash prefix ("" for the root itself): a file's path from the folder is its
		// root-relative path without this prefix. Used only when m_IsUnderRoot: the folder is at or below the root.
		std::string m_FolderFromRoot;
		bool m_IsUnderRoot = false;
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
		// by the folder of a file (relative to the root, forward slashes): the lookup of its .codeformat is done once per folder
		mutable std::unordered_map<std::string, std::shared_ptr<const ConfigExcludes>> m_FolderConfigs;
		// files the pass ran on / files MayHaveNestedAnonymousNamespace ruled out (--benchmark)
		mutable std::atomic<std::size_t> m_Parsed{ 0 };
		mutable std::atomic<std::size_t> m_Skipped{ 0 };
	};

	// False when the text cannot hold an anonymous namespace inside a named one, found without the pass: `code` is the file with
	// comments, literals and directives blanked, `braces` the offsets of its `{` and `}`. True means only that the codeformat pass
	// has to decide (an anonymous namespace inside a named one's braces, or braces that do not balance). A superset of what the
	// pass moves, so a file this rules out is never listed by it.
	bool MayHaveNestedAnonymousNamespace(std::string_view code, const std::vector<u32>& braces);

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
	// decides `Exclude:`. False with `error` set when that .codeformat does not parse (`isMovable` is then false). `isPossible`
	// false (MayHaveNestedAnonymousNamespace found none) skips the pass: nothing can move.
	bool HasMovableAnonymousNamespace
	(
		const AnonymousNamespaceCheck& check,
		std::string_view relativePath,
		std::string_view bytes,
		bool isPossible,
		bool& isMovable,
		std::string& error
	);
} // namespace prismlint
