// Source/Render/RenderDocCapture.cpp
// RenderDoc in-application API: library opened through SDL at run time, one capture around one frame. See RenderDocCapture.h.

#include "Render/RenderDocCapture.h"

#include <cstring>

#include "SDL3/SDL.h"

#include "renderdoc_app.h"

namespace
{
	// The first version of the API table that has every call used here (StartFrameCapture, EndFrameCapture, GetCapture).
	constexpr RENDERDOC_Version REQUIRED_API_VERSION = eRENDERDOC_API_Version_1_6_0;
	// The capture of the process's one device and window: RenderDoc takes null for "the only one".
	constexpr RENDERDOC_DevicePointer ANY_DEVICE = nullptr;
	constexpr RENDERDOC_WindowHandle ANY_WINDOW = nullptr;
	// RenderDoc's "call succeeded" result of RENDERDOC_GetAPI
	constexpr int RENDERDOC_GET_API_SUCCESS = 1;
} // namespace

namespace render
{
	RenderDocStatus OpenRenderDocCapture(RenderDocCapture& capture, const char* libraryName, const char* filePathTemplate)
	{
		capture = {};
		SDL_SharedObject* library = SDL_LoadObject(libraryName);

		if (library == nullptr)
		{
			return RenderDocStatus::LIBRARY_NOT_FOUND;
		}

		const SDL_FunctionPointer entryPoint = SDL_LoadFunction(library, "RENDERDOC_GetAPI");

		if (entryPoint == nullptr)
		{
			return RenderDocStatus::ENTRY_POINT_NOT_FOUND;
		}

		const pRENDERDOC_GetAPI getApi = reinterpret_cast<pRENDERDOC_GetAPI>(entryPoint);
		RENDERDOC_API_1_7_0* api = nullptr;

		const int getApiResult = getApi(REQUIRED_API_VERSION, reinterpret_cast<void**>(&api));

		if (getApiResult != RENDERDOC_GET_API_SUCCESS || api == nullptr)
		{
			return RenderDocStatus::API_NOT_SUPPORTED;
		}

		if (filePathTemplate != nullptr)
		{
			api->SetCaptureFilePathTemplate(filePathTemplate);
		}

		capture.m_Api = api;

		return RenderDocStatus::OK;
	}

	bool IsRenderDocOpen(const RenderDocCapture& capture)
	{
		return capture.m_Api != nullptr;
	}

	void BeginRenderDocFrame(RenderDocCapture& capture)
	{
		if (capture.m_Api == nullptr || capture.m_IsCapturing)
		{
			return;
		}

		capture.m_Api->StartFrameCapture(ANY_DEVICE, ANY_WINDOW);
		capture.m_IsCapturing = true;
	}

	bool EndRenderDocFrame(RenderDocCapture& capture)
	{
		if (capture.m_Api == nullptr || !capture.m_IsCapturing)
		{
			return false;
		}

		capture.m_IsCapturing = false;
		const bool isWritten = capture.m_Api->EndFrameCapture(ANY_DEVICE, ANY_WINDOW) != 0;

		if (!isWritten)
		{
			return false;
		}

		const u32 captureCount = capture.m_Api->GetNumCaptures();

		if (captureCount == 0)
		{
			return false;
		}

		u32 pathLength = 0;
		u64 timestamp = 0;
		// first the length (a null buffer asks for it), then the path of the newest capture
		capture.m_Api->GetCapture(captureCount - 1, nullptr, &pathLength, &timestamp);

		if (pathLength == 0 || pathLength >= RENDERDOC_PATH_CAPACITY)
		{
			return false;
		}

		if (capture.m_Api->GetCapture(captureCount - 1, capture.m_LastPath, &pathLength, &timestamp) == 0)
		{
			capture.m_LastPath[0] = '\0';

			return false;
		}

		++capture.m_CaptureCount;

		return true;
	}

	const char* DefaultRenderDocLibraryName()
	{
#if defined(_WIN32)
		return "renderdoc.dll";
#elif defined(__ANDROID__)
		return "libVkLayer_GLES_RenderDoc.so";
#else
		return "librenderdoc.so";
#endif
	}

	const char* GetRenderDocStatusName(RenderDocStatus status)
	{
		switch (status)
		{
			case RenderDocStatus::OK: return "ok";
			case RenderDocStatus::LIBRARY_NOT_FOUND: return "the RenderDoc library was not found";
			case RenderDocStatus::ENTRY_POINT_NOT_FOUND: return "the library has no RENDERDOC_GetAPI";
			case RenderDocStatus::API_NOT_SUPPORTED: return "the library does not offer API version 1.6.0";
		}

		return "unknown";
	}
} // namespace render
