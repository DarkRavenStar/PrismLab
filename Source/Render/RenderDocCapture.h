// Source/Render/RenderDocCapture.h
// One frame inside a RenderDoc capture, through RenderDoc's in-application API (ThirdParty/renderdoc/renderdoc_app.h).
//
// Why:
//   - For the headless tools: an offscreen frame never presents, so RenderDoc sees no frame boundary of its own.
//   - The program has to start and end the capture around the frame it wants.
//   - The frame needs no window and no present.
//
// How it works:
//   - Nothing links against RenderDoc.
//   - OpenRenderDocCapture loads the library at run time, and only when a tool asks for it.
//   - Without RenderDoc (never opened, or the library not found) every call below does nothing.
//
// Threads:
//   - Single-thread use: the calls come from the thread that submits the frame.

#pragma once

#include "Core/BasicTypes.h"

// RenderDoc's table of in-application calls (the newest version of the vendored header; it is asked for as version 1.6.0, whose
// entries it starts with)
struct RENDERDOC_API_1_7_0;

namespace render
{
	enum class RenderDocStatus : u8
	{
		OK,
		LIBRARY_NOT_FOUND,
		ENTRY_POINT_NOT_FOUND,
		API_NOT_SUPPORTED,
	};

	// The longest capture file path kept for the report.
	constexpr u32 RENDERDOC_PATH_CAPACITY = 512;

	struct RenderDocCapture
	{
		// the in-application API table of the loaded library; null while closed
		const RENDERDOC_API_1_7_0* m_Api = nullptr;
		// true between BeginRenderDocFrame and EndRenderDocFrame
		bool m_IsCapturing = false;
		// captures this object has written
		u32 m_CaptureCount = 0;
		// the file of the last capture, empty before the first
		char m_LastPath[RENDERDOC_PATH_CAPACITY] = {};
	};

	// Loads `libraryName` (a library RenderDoc already injected is reused, not loaded again) and takes its API table.
	// `filePathTemplate` is where the captures go (RenderDoc appends _frameN.rdc); null keeps RenderDoc's own default.
	// Call it before the graphics device exists: RenderDoc hooks the API when the application starts it.
	// The library stays loaded until the process ends. On an error `capture` stays closed.
	[[nodiscard]] RenderDocStatus OpenRenderDocCapture
	(
		RenderDocCapture& capture,
		const char* libraryName,
		const char* filePathTemplate
	);

	// True when OpenRenderDocCapture succeeded: the calls below do something.
	[[nodiscard]] bool IsRenderDocOpen(const RenderDocCapture& capture);

	// Starts the capture of every command submitted until EndRenderDocFrame. No-op when closed or already capturing.
	void BeginRenderDocFrame(RenderDocCapture& capture);

	// Ends the capture and writes the file. True when a capture file was written (its path is in m_LastPath); false when
	// closed, when no capture was begun, or when RenderDoc could not write it.
	[[nodiscard]] bool EndRenderDocFrame(RenderDocCapture& capture);

	// The library file name of the platform (renderdoc.dll, librenderdoc.so).
	[[nodiscard]] const char* DefaultRenderDocLibraryName();

	[[nodiscard]] const char* GetRenderDocStatusName(RenderDocStatus status);
} // namespace render
