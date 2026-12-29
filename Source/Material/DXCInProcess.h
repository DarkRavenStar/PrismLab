// Source/Material/DXCInProcess.h
// In-process DXC, so a compile costs no process start.
//
// How it works:
//   - dxcompiler.dll is loaded once, with one IDxcCompiler3 per calling thread.
//   - Internal to ShaderService (ShaderServiceDesc::m_UseInProcessCompiler, on by default).
//   - Where this is not built or the library is not found, the service uses the dxc child process.
//
// BUILT:
//   - Only where the DXC API header is present at configure time and the target is Windows.
//   - The header is dxc/dxcapi.h from the Vulkan SDK, found through $VULKAN_SDK or PRISMLAB_DXC_INCLUDE_DIR.
//   - Elsewhere DXCLibraryLoad returns null.
//
// THREADS:
//   - DXCCompileInProcess may be called from any number of threads.
//     The shader service calls it from the job system's blocking threads.
//   - Each calling thread gets its own compiler instance on its first compile and keeps it.
//   - DXC's objects are not thread-safe and are meant to be used on the thread that created them.
//     Source: https://github.com/microsoft/DirectXShaderCompiler/wiki/Using-dxc.exe-and-dxcompiler.dll
//   - No thread is created here.
//
// CANCELLATION:
//   - A running compile cannot be interrupted. The caller checks its flag before and after.

#pragma once

#include <string>
#include <vector>

#include "Core/BasicTypes.h"

namespace material
{
	struct ShaderRequest;

	struct DXCLibrary;

	// True when this build can load the DXC library (header found, Windows).
	bool IsDXCLibraryBuilt();

	// Loads dxcompiler(.dll) from the folder of `dxcPath` (the dxc executable). `dxilFolder` (may be empty) is the folder of the
	// signing dxil.dll: it is loaded first by full path, so dxcompiler finds it by name without any change to PATH.
	// Null with `error` set when dxcompiler cannot be loaded.
	DXCLibrary* DXCLibraryLoad(const std::string& dxcPath, const std::string& dxilFolder, std::string* error);

	// Wait for all compiles and instance-count reads to finish before unloading; accepts null.
	void DXCLibraryUnload(DXCLibrary* library);

	struct DXCCompileOutput
	{
		bool m_IsOk = false;
		std::vector<u8> m_Blob{}; // DXIL or SPIR-V
		std::string m_Message{}; // compiler messages (errors and warnings)
	};

	// Compiles `request` with the same options the child-process path passes to dxc.exe (-HV 2021, -T, -E, and for SPIR-V
	// -spirv -fspv-target-env=vulkan1.1).
	DXCCompileOutput DXCCompileInProcess(DXCLibrary& library, const ShaderRequest& request);

	// Number of compiler instances created so far (one per thread that compiled; tests and the benchmark print it).
	u32 DXCInstanceCount(const DXCLibrary& library);
} // namespace material
