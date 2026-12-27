// Source/Core/ErrorText.h
// The text of a failure for a function that takes `std::string* error`. A caller that only wants the yes or no passes null.
// Who calls it: the document, clipboard, scene and tour readers.

#pragma once

#include <string>

namespace core
{
	inline void SetErrorText(std::string* error, const std::string& text)
	{
		if (error != nullptr)
		{
			*error = text;
		}
	}
} // namespace core
