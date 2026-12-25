// Source/Fuzz/DocumentFuzz.cpp
// File > Open: any bytes. A document that loads must save to text that loads again and saves the same.

#include <memory>
#include <string>
#include <string_view>

#include "Fuzz/EditorFuzzSupport.h"

#include "Editor/DocumentFile.h"

namespace
{
	std::unique_ptr<editor::MaterialDocument> Load(std::string_view text, u32* skippedLinkCount)
	{
		editor::DocumentFile file;
		std::string error;

		if (!editor::ReadDocumentText(fuzz::EditorRegistry(), text, file, &error))
		{
			return nullptr;
		}

		if (!editor::ValidateDocumentFile(file, &error))
		{
			return nullptr;
		}

		return editor::BuildDocumentFromFile(file, "fuzzed", &error, skippedLinkCount);
	}

	std::string Save(const editor::MaterialDocument& document)
	{
		return editor::WriteDocumentText(fuzz::EditorRegistry(), editor::DescribeDocumentFile(document));
	}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::string_view text(reinterpret_cast<const char*>(data), size);
	const std::unique_ptr<editor::MaterialDocument> document = Load(text, nullptr);

	if (!document)
	{
		return 0;
	}

	const std::string saved = Save(*document);
	u32 skippedLinkCount = 0;
	const std::unique_ptr<editor::MaterialDocument> reloaded = Load(saved, &skippedLinkCount);
	FUZZ_REQUIRE(reloaded != nullptr, "a saved document does not load:\n" + saved);
	FUZZ_REQUIRE(skippedLinkCount == 0, "a saved document loses links:\n" + saved);
	const std::string savedAgain = Save(*reloaded);
	FUZZ_REQUIRE(savedAgain == saved, "save, load, save differs:\n" + saved + "\n----\n" + savedAgain);

	return 0;
}
