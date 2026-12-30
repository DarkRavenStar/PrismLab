// Source/Material/DXCInProcess.cpp
// In-process DXC (see DXCInProcess.h).

#include "Material/DXCInProcess.h"

#include "Material/ShaderService.h"

#if defined(PRISMLAB_HAS_DXC_API) && defined(_WIN32)

#include <atomic>
#include <mutex>
#include <string>
#include <utility>

#include <windows.h>
#include <objbase.h> // IUnknown, IStream: the DXC header needs them and WIN32_LEAN_AND_MEAN drops them

// clang-format off: must stay after objbase.h
#ifndef _Maybenull_
#define _Maybenull_  // SAL annotation the header uses; some mingw headers (zig) do not define it
#endif
#include <dxc/dxcapi.h>
// clang-format on

namespace
{
	// The paths of the service are UTF-8 (ShaderServiceDesc); LoadLibraryExA would read them in the ANSI code page.
	HMODULE LoadLibraryFromUTF8Path(const std::string& path)
	{
		const int length = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);

		if (length <= 0)
		{
			return nullptr;
		}

		std::wstring wide(static_cast<size_t>(length), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), length);

		return LoadLibraryExW(wide.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	}

	// Interface ids written out (values from dxc/dxcapi.h CROSS_PLATFORM_UUIDOF): __uuidof is an MSVC extension that gcc and
	// the clang of the mingw toolchains reject or leave undefined.
	constexpr GUID INTERFACE_ID_IDXCCOMPILER3 =
	{
		.Data1 = 0x228B4687,
		.Data2 = 0x5A6A,
		.Data3 = 0x4730,
		.Data4 = { 0x90, 0x0C, 0x97, 0x02, 0xB2, 0x20, 0x3F, 0x54 },
	};
	constexpr GUID INTERFACE_ID_IDXCRESULT =
	{
		.Data1 = 0x58346CDA,
		.Data2 = 0xDDE7,
		.Data3 = 0x4497,
		.Data4 = { 0x94, 0x61, 0x6F, 0x87, 0xAF, 0x5E, 0x06, 0x59 },
	};
	constexpr GUID INTERFACE_ID_IDXCBLOBUTF8 =
	{
		.Data1 = 0x3DA636C9,
		.Data2 = 0xBA71,
		.Data3 = 0x4024,
		.Data4 = { 0xA3, 0x01, 0x30, 0xCB, 0xF1, 0x25, 0x30, 0x5B },
	};
	constexpr GUID INTERFACE_ID_IDXCBLOB =
	{
		.Data1 = 0x8BA5FB08,
		.Data2 = 0x5195,
		.Data3 = 0x40E2,
		.Data4 = { 0xAC, 0x58, 0x0D, 0x98, 0x9C, 0x3A, 0x01, 0x02 },
	};

	using DXCCreateInstanceFunction = HRESULT(__stdcall*)(REFCLSID, REFIID, LPVOID*);

	// Minimal owner of one COM reference (no ATL here).
	template <typename Interface>
	struct ComReference
	{
		Interface* m_Pointer = nullptr;

		ComReference() = default;
		ComReference(const ComReference&) = delete;
		ComReference& operator=(const ComReference&) = delete;

		~ComReference()
		{
			if (m_Pointer)
			{
				m_Pointer->Release();
			}
		}

		void** Receive()
		{
			return reinterpret_cast<void**>(&m_Pointer);
		}
	};

	std::wstring Widen(const std::string& text)
	{
		std::wstring wide;
		wide.reserve(text.size());

		for (const char c : text)
		{
			// options and entry names are ASCII
			wide.push_back(static_cast<wchar_t>(static_cast<u8>(c)));
		}

		return wide;
	}
} // namespace

namespace material
{
	struct DXCLibrary
	{
		HMODULE m_Module = nullptr;
		HMODULE m_DxilModule = nullptr; // the signing dxil.dll preloaded by path, or null
		DXCCreateInstanceFunction m_CreateInstance = nullptr;
		std::mutex m_Mutex;
		// one per calling thread: DXC objects are created and used on one thread
		std::vector<std::pair<DWORD, IDxcCompiler3*>> m_Compilers;
		std::atomic<u32> m_InstanceCount = 0;
	};

	bool IsDXCLibraryBuilt()
	{
		return true;
	}

	DXCLibrary* DXCLibraryLoad(const std::string& dxcPath, const std::string& dxilFolder, std::string* error)
	{
		HMODULE dxilModule = nullptr;

		if (!dxilFolder.empty())
		{
			const std::string dxilPath = dxilFolder + "/dxil.dll";
			// stays loaded: dxcompiler resolves "dxil.dll" to it
			dxilModule = LoadLibraryFromUTF8Path(dxilPath);
		}

		const size_t slash = dxcPath.find_last_of("/\\");
		const std::string folder = slash == std::string::npos ? std::string() : dxcPath.substr(0, slash + 1);

		if (folder.empty())
		{
			// A bare name would be searched along the standard order, current directory included (DLL planting).
			if (dxilModule)
			{
				FreeLibrary(dxilModule);
			}

			if (error)
			{
				*error = "the in-process compiler needs a dxc path with a folder, not the bare name " + dxcPath;
			}

			return nullptr;
		}

		const std::string libraryPath = folder + "dxcompiler.dll";
		HMODULE module = LoadLibraryFromUTF8Path(libraryPath);

		if (!module)
		{
			if (dxilModule)
			{
				FreeLibrary(dxilModule);
			}

			if (error)
			{
				*error = "cannot load " + libraryPath;
			}

			return nullptr;
		}

		const FARPROC create = GetProcAddress(module, "DxcCreateInstance");

		if (!create)
		{
			FreeLibrary(module);

			if (dxilModule)
			{
				FreeLibrary(dxilModule);
			}

			if (error)
			{
				*error = libraryPath + " has no DxcCreateInstance";
			}

			return nullptr;
		}

		DXCLibrary* library = new DXCLibrary();
		library->m_Module = module;
		library->m_DxilModule = dxilModule;
		library->m_CreateInstance = reinterpret_cast<DXCCreateInstanceFunction>(reinterpret_cast<void*>(create));

		return library;
	}

	void DXCLibraryUnload(DXCLibrary* library)
	{
		if (!library)
		{
			return;
		}

		for (const auto& entry : library->m_Compilers)
		{
			entry.second->Release();
		}

		FreeLibrary(library->m_Module);

		if (library->m_DxilModule)
		{
			FreeLibrary(library->m_DxilModule);
		}

		delete library;
	}

	u32 DXCInstanceCount(const DXCLibrary& library)
	{
		return library.m_InstanceCount.load();
	}

	// The compiler of this thread: created on its first compile, kept for the thread's later ones. DXC documents
	// DxcCreateInstance as thread-safe and its objects as not, to be used on the thread that made them; a job-system blocking
	// thread lives as long as the system, so each keeps one instance and never shares it. Null when it cannot be created.
	static IDxcCompiler3* AcquireThreadCompiler(DXCLibrary& library)
	{
		const DWORD threadId = GetCurrentThreadId();
		IDxcCompiler3* compiler = nullptr;
		{
			std::lock_guard<std::mutex> lock(library.m_Mutex);

			for (const auto& entry : library.m_Compilers)
			{
				if (entry.first == threadId)
				{
					compiler = entry.second;
				}
			}
		}
		if (!compiler)
		{
			if (FAILED
			(
				library.m_CreateInstance(CLSID_DxcCompiler, INTERFACE_ID_IDXCCOMPILER3, reinterpret_cast<void**>(&compiler))
			))
			{
				return nullptr;
			}

			std::lock_guard<std::mutex> lock(library.m_Mutex);
			library.m_Compilers.emplace_back(threadId, compiler);
			++library.m_InstanceCount;
		}

		return compiler;
	}

	// Moves the errors and the object blob of a finished compile into `output`.
	static void ReadDXCResult(IDxcResult& result, DXCCompileOutput& output)
	{
		ComReference<IDxcBlobUtf8> errors;

		const HRESULT errorsResult = result.GetOutput(DXC_OUT_ERRORS, INTERFACE_ID_IDXCBLOBUTF8, errors.Receive(), nullptr);

		const bool didGetErrors = SUCCEEDED(errorsResult);
		bool hasErrors = didGetErrors && errors.m_Pointer != nullptr;

		if (hasErrors)
		{
			hasErrors = errors.m_Pointer->GetStringLength() > 0;
		}

		if (hasErrors)
		{
			output.m_Message.assign(errors.m_Pointer->GetStringPointer(), errors.m_Pointer->GetStringLength());
		}

		HRESULT status = E_FAIL;
		result.GetStatus(&status);
		ComReference<IDxcBlob> blob;
		bool hasObjectBlob = SUCCEEDED(status);

		if (hasObjectBlob)
		{
			const HRESULT objectResult = result.GetOutput(DXC_OUT_OBJECT, INTERFACE_ID_IDXCBLOB, blob.Receive(), nullptr);

			hasObjectBlob = SUCCEEDED(objectResult) && blob.m_Pointer != nullptr;
		}

		if (hasObjectBlob)
		{
			hasObjectBlob = blob.m_Pointer->GetBufferSize() > 0;
		}

		if (hasObjectBlob)
		{
			const u8* bytes = static_cast<const u8*>(blob.m_Pointer->GetBufferPointer());
			output.m_Blob.assign(bytes, bytes + blob.m_Pointer->GetBufferSize());
			output.m_IsOk = true;
		}
		else if (output.m_Message.empty())
		{
			output.m_Message = "dxcompiler produced no output";
		}
	}

	DXCCompileOutput DXCCompileInProcess(DXCLibrary& library, const ShaderRequest& request)
	{
		DXCCompileOutput output;
		IDxcCompiler3* compiler = AcquireThreadCompiler(library);

		if (!compiler)
		{
			output.m_Message = "DxcCreateInstance(IDxcCompiler3) failed";

			return output;
		}

		std::vector<std::wstring> argumentText =
		{
			L"-E",
			Widen(request.m_EntryPoint),
			L"-T",
			Widen(request.m_Profile),
			L"-HV",
			L"2021",
		};

		if (request.m_Target == ShaderTarget::SPIRV)
		{
			argumentText.push_back(L"-spirv");
			argumentText.push_back(L"-fspv-target-env=vulkan1.1");
		}

		std::vector<LPCWSTR> arguments;

		for (const std::wstring& text : argumentText)
		{
			arguments.push_back(text.c_str());
		}

		DxcBuffer source
		{
			.Ptr = request.m_Hlsl.data(),
			.Size = request.m_Hlsl.size(),
			.Encoding = DXC_CP_UTF8,
		};

		ComReference<IDxcResult> result;
		const HRESULT compileCall = compiler->Compile
		(
			&source,
			arguments.data(),
			static_cast<UINT32>(arguments.size()),
			nullptr,
			INTERFACE_ID_IDXCRESULT,
			result.Receive()
		);

		const bool isCompileCallFailed = FAILED(compileCall);

		if (isCompileCallFailed || !result.m_Pointer)
		{
			output.m_Message = "IDxcCompiler3::Compile failed";
		}
		else
		{
			ReadDXCResult(*result.m_Pointer, output);
		}

		return output;
	}
} // namespace material

#else // no DXC API header at configure time, or not Windows: the child-process path only

namespace material
{
	struct DXCLibrary
	{};

	bool IsDXCLibraryBuilt()
	{
		return false;
	}

	DXCLibrary* DXCLibraryLoad(const std::string&, const std::string&, std::string* error)
	{
		if (error)
		{
			*error = "this build has no in-process DXC (dxc/dxcapi.h not found at configure time, or not Windows)";
		}

		return nullptr;
	}

	void DXCLibraryUnload(DXCLibrary*) {}

	DXCCompileOutput DXCCompileInProcess(DXCLibrary&, const ShaderRequest&)
	{
		DXCCompileOutput output;
		output.m_Message = "this build has no in-process DXC";

		return output;
	}

	u32 DXCInstanceCount(const DXCLibrary&)
	{
		return 0;
	}
}  // namespace material

#endif
