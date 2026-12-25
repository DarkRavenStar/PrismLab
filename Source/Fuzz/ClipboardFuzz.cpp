// Source/Fuzz/ClipboardFuzz.cpp
// Edit > Paste: any clipboard text. What pastes must leave a document that saves and loads.

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Fuzz/EditorFuzzSupport.h"

#include "Editor/DocumentFile.h"
#include "Editor/NodeClipboard.h"

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::string_view text(reinterpret_cast<const char*>(data), size);
	std::string error;
	static const editor::DocumentFile emptyFile;
	const std::unique_ptr<editor::MaterialDocument> document = editor::BuildDocumentFromFile(emptyFile, "fuzzed", &error);
	FUZZ_REQUIRE(document != nullptr, error);
	editor::DocumentFile copied;

	if (!editor::ReadClipboardText(fuzz::EditorRegistry(), text, editor::ClipboardType(*document), copied, &error))
	{
		return 0;
	}

	std::vector<std::string> skippedTypes;
	const editor::NodeInsertion insertion =
		editor::PlanNodeInsertion(copied, document->NodeTypes(), document->CanAddReroute(), skippedTypes);

	document->InsertNodes(insertion, "Paste");
	document->Update();
	const std::string saved = editor::WriteDocumentText(fuzz::EditorRegistry(), editor::DescribeDocumentFile(*document));
	editor::DocumentFile file;
	FUZZ_REQUIRE(editor::ReadDocumentText(fuzz::EditorRegistry(), saved, file, &error), error + "\n" + saved);
	FUZZ_REQUIRE(editor::ValidateDocumentFile(file, &error), error + "\n" + saved);
	FUZZ_REQUIRE(document->Undo() || insertion.m_Nodes.empty(), "a paste with nodes made no undo step");

	return 0;
}
