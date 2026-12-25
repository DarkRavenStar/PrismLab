// Source/Fuzz/SettingsFuzz.cpp
// The settings file read at every start: any bytes. What reads must write and read back the same.

#include <string>
#include <string_view>

#include "Fuzz/EditorFuzzSupport.h"

#include "Editor/Settings.h"

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::string_view text(reinterpret_cast<const char*>(data), size);
	editor::UserSettings settings;
	std::string error;

	if (!editor::ReadSettingsText(fuzz::EditorRegistry(), text, settings, &error))
	{
		return 0;
	}

	const std::string written = editor::WriteSettingsText(fuzz::EditorRegistry(), settings);
	editor::UserSettings again;
	FUZZ_REQUIRE(editor::ReadSettingsText(fuzz::EditorRegistry(), written, again, &error), error + "\n" + written);
	FUZZ_REQUIRE(editor::WriteSettingsText(fuzz::EditorRegistry(), again) == written, "settings write, read, write differs");

	return 0;
}
