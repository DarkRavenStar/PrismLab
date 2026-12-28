// Source/Editor/SelfTestDisabled.cpp
// What PrismLabEditor links instead of SelfTest*.cpp when ENGINE_EDITOR_SELFTEST is OFF (release packages): no scripted case, no
// demo. EditorArguments refuses --selftest before any of this runs, and IsDemoName knows no demo, so the host reports
// "unknown demo" and exits 2; the other functions are never reached and do nothing.

#include "Editor/SelfTest.h"

namespace editor
{
	SelfTestFrameInfo GetSelfTestFrameInfo(const SelfTest&)
	{
		return {};
	}

	void SelfTestBeforeFrame(SelfTest&, Workspace&) {}

	void SelfTestAfterFrame(SelfTest&, Workspace&) {}

	void RestoreSelfTestClipboard(SelfTest&) {}

	bool IsDemoName(const char*)
	{
		return false;
	}

	void DemoBeforeFrame(const char*, i32, Workspace&) {}
} // namespace editor
