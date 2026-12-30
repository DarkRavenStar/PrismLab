// Source/Fuzz/UndoFileSeed.h
// The document the .undo file inputs are loaded into, and what the loader is told about it: shared by the fuzzer and
// the test of Source/Fuzz/Tests.

#pragma once

#include <memory>
#include <string>

#include "Fuzz/EditorFuzzSupport.h"

#include "Editor/DocumentFile.h"
#include "Editor/DocumentTables.h"
#include "Graph/Graph.h"
#include "Undo/UndoFile.h"

namespace fuzz
{
	// stands for the hash of the saved document: the mutator writes it into every input
	inline constexpr u64 UNDO_DOCUMENT_HASH = 0x1234;

	inline const editor::DocumentFile& BaseFile()
	{
		static const editor::DocumentFile file = []
		{
			editor::DocumentFile built;
			built.m_Nodes.push_back
			(
				{
					.m_Type = "OpenPbrSurface",
					.m_Settings = {},
				}
			);

			built.m_Nodes.push_back
			(
				{
					.m_Type = "MaterialOutput",
					.m_Settings = {},
				}
			);

			built.m_Nodes.push_back
			(
				{
					.m_Type = "RGB",
					.m_Settings = {},
				}
			);

			built.m_Links.push_back
			(
				{
					.m_FromNode = 0,
					.m_FromOutput = 0,
					.m_ToNode = 1,
					.m_ToInput = 0,
				}
			);

			return built;
		}();

		return file;
	}

	inline std::unique_ptr<editor::MaterialDocument> BuildBase()
	{
		std::string error;
		std::unique_ptr<editor::MaterialDocument> document = editor::BuildDocumentFromFile(BaseFile(), "fuzzed", &error);
		FUZZ_REQUIRE(document != nullptr, error);

		return document;
	}

	inline undo::UndoFileContext Context()
	{
		static const undo::ChangeDomain* const DOMAINS[] =
		{
			&graph::GRAPH_CHANGES,
			&editor::GRAPH_DOCUMENT_CHANGES,
		};

		return
		{
			.m_Domains = DOMAINS,
			.m_Registry = &EditorRegistry(),
			.m_DocumentHash = UNDO_DOCUMENT_HASH,
		};
	}
} // namespace fuzz
