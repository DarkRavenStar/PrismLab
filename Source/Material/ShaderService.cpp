// Source/Material/ShaderService.cpp
// DXC discovery, the blocking lane of the job system, and the memory + disk shader cache. A compile runs in this process
// through dxcompiler, as a dxc child process, or through glslang for SPIR-V when DXC is absent. A child process can be
// terminated; an in-process compile runs to completion.

#include "Material/ShaderService.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <sstream> // IWYU pragma: keep, used on Linux
#include <string>
#include <tuple>
#include <vector>

#include "Compression/Compress.h"
#include "Core/FlatMap.h"
#include "Core/Hash.h"
#include "Jobs/JobSystem.h"
#include "Material/DXCInProcess.h"
#include "Material/GlslangCompiler.h"
#include "Material/ShaderCache.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

#ifdef _WIN32
#include <windows.h>

// MinGW's winreg.h does not declare it. Value from the Windows SDK winreg.h, documented for RegGetValue's dwFlags:
// https://learn.microsoft.com/en-us/windows/win32/api/winreg/nf-winreg-reggetvaluea (RRF_SUBKEY_WOW6432KEY = 0x00020000,
// read the 32-bit registry view of the key).
#ifndef RRF_SUBKEY_WOW6432KEY
#define RRF_SUBKEY_WOW6432KEY 0x00020000
#endif
#else
#include <cerrno>
#include <csignal>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char** environ;
#endif

namespace
{

	namespace fs = std::filesystem;

	// how often a running DXC is checked for completion or cancellation
	constexpr u32 POLL_MS = 2;
	// A larger file of the shader cache is a miss, found before it is read into memory.
	constexpr u64 MAXIMUM_DISK_BLOB_BYTES = 64ull << 20;

	// Every path string of the service (the cache folder, the DXC and DXIL paths, the arguments of the child) is UTF-8. A
	// narrow std::filesystem::path and the narrow Windows calls read it in the ANSI code page, which breaks a name with a
	// character the code page lacks (a user folder named in Greek or Chinese), so these two helpers and the wide Windows calls
	// below are the only way in and out.
	fs::path PathFromUTF8(const std::string& text)
	{
		return fs::path(std::u8string(text.begin(), text.end()));
	}

	std::string UTF8Generic(const fs::path& path)
	{
		const std::u8string utf8 = path.generic_u8string();

		return std::string(utf8.begin(), utf8.end());
	}

#ifdef _WIN32
	std::wstring WideFromUTF8(const std::string& text)
	{
		if (text.empty())
		{
			return {};
		}

		const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
		std::wstring wide(static_cast<size_t>(length > 0 ? length : 0), L'\0');

		if (length > 0)
		{
			MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
		}

		return wide;
	}

	std::string UTF8FromWide(const wchar_t* wide, size_t count)
	{
		if (count == 0)
		{
			return {};
		}

		const int length = WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(count), nullptr, 0, nullptr, nullptr);
		std::string text(static_cast<size_t>(length > 0 ? length : 0), '\0');

		if (length > 0)
		{
			WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(count), text.data(), length, nullptr, nullptr);
		}

		return text;
	}
#endif

	struct ProcessResult
	{
		bool m_HasStarted = false;
		bool m_WasCanceled = false;
		int m_ExitCode = -1;
	};

#ifdef _WIN32
	// The environment of this process with `folder` (UTF-8) put in front of PATH, as the double-NUL-terminated wide block
	// CreateProcessW takes. Only the child sees it: the PATH of this process is not touched (editing it, as
	// SDL_setenv_unsafe does, is unsafe while other threads may be reading it).
	std::vector<wchar_t> EnvironmentBlockWithPathFirst(const std::string& folder)
	{
		std::vector<wchar_t> block;
		wchar_t* strings = GetEnvironmentStringsW();

		if (!strings)
		{
			return block;
		}

		const std::wstring wideFolder = WideFromUTF8(folder);
		bool isPathWritten = false;

		for (const wchar_t* entry = strings; *entry; entry += std::wcslen(entry) + 1)
		{
			const size_t length = std::wcslen(entry);
			std::wstring text(entry, length);

			// an empty "PATH=" is the PATH entry too
			const bool isPathPrefix = _wcsnicmp(entry, L"PATH=", 5) == 0;
			const bool isPathEntry = length >= 5 && isPathPrefix;

			if (!isPathWritten && isPathEntry)
			{
				text = L"PATH=" + wideFolder + (length > 5 ? L";" + std::wstring(entry + 5) : std::wstring());
				isPathWritten = true;
			}

			block.insert(block.end(), text.begin(), text.end());
			block.push_back(L'\0');
		}

		if (!isPathWritten)
		{
			const std::wstring text = L"PATH=" + wideFolder;
			block.insert(block.end(), text.begin(), text.end());
			block.push_back(L'\0');
		}

		block.push_back(L'\0');
		FreeEnvironmentStringsW(strings);

		return block;
	}
#endif

#ifdef _WIN32
	// Adds `argument` in quotes to `commandLine`, so that the C runtime of the child reads it back unchanged: a quote and the
	// backslashes right before a quote, the closing one included, get a backslash each.
	void AppendQuotedArgument(std::wstring& commandLine, const std::wstring& argument)
	{
		if (!commandLine.empty())
		{
			commandLine += L' ';
		}

		commandLine += L'"';
		size_t backslashCount = 0;

		for (const wchar_t character : argument)
		{
			if (character == L'"')
			{
				commandLine.append(backslashCount + 1, L'\\');
			}

			backslashCount = character == L'\\' ? backslashCount + 1 : 0;
			commandLine += character;
		}

		commandLine.append(backslashCount, L'\\');
		commandLine += L'"';
	}
#endif

	// Runs `args` (args[0] = program) with stdout and stderr written to `outputPath`; polls `cancel` and kills the child
	// when set.
	ProcessResult RunProcess
	(
		const std::vector<std::string>& args,
		const std::atomic<bool>& isCancelRequested,
		const fs::path& outputPath,
		const std::string& dxilFolder = {}
	)
	{
		ProcessResult result;
#ifdef _WIN32
		// The arguments are UTF-8; the child gets them as UTF-16 (CreateProcessW).
		std::wstring commandLine;

		for (const std::string& a : args)
		{
			AppendQuotedArgument(commandLine, WideFromUTF8(a));
		}

		SECURITY_ATTRIBUTES inherit
		{
			.nLength = sizeof(SECURITY_ATTRIBUTES),
			.lpSecurityDescriptor = nullptr,
			.bInheritHandle = TRUE,
		};

		HANDLE nullDevice = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

		const DWORD shareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
		HANDLE output =
			CreateFileW(outputPath.c_str(), GENERIC_WRITE, shareAll, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

		if (output == INVALID_HANDLE_VALUE)
		{
			output = nullDevice;
		}

		// The child inherits only these handles. With plain bInheritHandles = TRUE it would inherit every inheritable
		// handle of this process, including a file another compile thread has open for writing at that moment (CRT fopen
		// handles are inheritable): that thread's DXC then fails to open its own source with a sharing violation for as
		// long as this child runs ("being used by another process"), which fails compiles intermittently.
		HANDLE inherited[2] = { nullDevice, output };
		const DWORD inheritedCount = output == nullDevice ? 1u : 2u;
		SIZE_T listSize = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &listSize);
		std::vector<char> listStorage(listSize);
		LPPROC_THREAD_ATTRIBUTE_LIST attributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(listStorage.data());

		const DWORD inheritedBytes = inheritedCount * sizeof(HANDLE);
		bool isAttributeListReady = InitializeProcThreadAttributeList(attributeList, 1, 0, &listSize) != FALSE;

		if (isAttributeListReady)
		{
			const DWORD_PTR attribute = PROC_THREAD_ATTRIBUTE_HANDLE_LIST;
			isAttributeListReady =
				UpdateProcThreadAttribute(attributeList, 0, attribute, inherited, inheritedBytes, nullptr, nullptr) != FALSE;
		}

		STARTUPINFOEXW startup{};
		startup.StartupInfo.cb = sizeof(startup);
		startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		startup.StartupInfo.hStdInput = nullDevice;
		startup.StartupInfo.hStdOutput = output;
		startup.StartupInfo.hStdError = output;
		startup.lpAttributeList = isAttributeListReady ? attributeList : nullptr;
		PROCESS_INFORMATION process{};
		std::vector<wchar_t> environment;

		if (!dxilFolder.empty())
		{
			environment = EnvironmentBlockWithPathFirst(dxilFolder);
		}

		const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
		bool created = false;

		if (isAttributeListReady)
		{
			LPSTARTUPINFOW info = &startup.StartupInfo;
			created = CreateProcessW
			(
				nullptr,
				commandLine.data(),
				nullptr,
				nullptr,
				TRUE,
				flags,
				environment.empty() ? nullptr : environment.data(),
				nullptr,
				info,
				&process
			) != FALSE;
		}

		if (isAttributeListReady)
		{
			DeleteProcThreadAttributeList(attributeList);
		}

		if (!created)
		{
			if (output != nullDevice)
			{
				CloseHandle(output);
			}

			CloseHandle(nullDevice);

			return result;
		}

		result.m_HasStarted = true;

		while (WaitForSingleObject(process.hProcess, POLL_MS) == WAIT_TIMEOUT)
		{
			if (isCancelRequested.load())
			{
				TerminateProcess(process.hProcess, 1);
				WaitForSingleObject(process.hProcess, INFINITE);
				result.m_WasCanceled = true;
				break;
			}
		}

		DWORD code = 1;
		GetExitCodeProcess(process.hProcess, &code);
		result.m_ExitCode = static_cast<int>(code);
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);

		if (output != nullDevice)
		{
			CloseHandle(output);
		}

		CloseHandle(nullDevice);
#else
		MARK_UNUSED(dxilFolder);  // only the Windows path builds an environment block
		std::vector<char*> argv;

		for (const std::string& a : args)
		{
			argv.push_back(const_cast<char*>(a.c_str()));
		}

		argv.push_back(nullptr);
		posix_spawn_file_actions_t actions;
		posix_spawn_file_actions_init(&actions);
		const std::string outputName = outputPath.string();
		posix_spawn_file_actions_addopen(&actions, 1, outputName.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);

		posix_spawn_file_actions_adddup2(&actions, 1, 2);
		pid_t pid = 0;
		const int spawned = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);

		posix_spawn_file_actions_destroy(&actions);

		if (spawned != 0)
		{
			return result;
		}

		result.m_HasStarted = true;
		int status = 0;
		bool isWaitFailed = false;

		while (true)
		{
			const pid_t waited = waitpid(pid, &status, WNOHANG);

			if (waited == pid)
			{
				break;  // the child ended; `status` describes how
			}

			if (waited < 0 && errno != EINTR)
			{
				// Not a result: `status` was never written, and zero would read as "exited with code 0".
				isWaitFailed = true;
				break;
			}

			if (isCancelRequested.load())
			{
				kill(pid, SIGKILL);
				waitpid(pid, &status, 0);
				result.m_WasCanceled = true;
				break;
			}

			const timespec pause{ 0, static_cast<long>(POLL_MS) * 1000000L };
			nanosleep(&pause, nullptr);
		}

		result.m_ExitCode = !isWaitFailed && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
		return result;
	}

#ifndef _WIN32
	// A new directory that only this user can open, named unpredictably (mkdtemp makes it with mode 0700). A fixed folder such
	// as /tmp/prismlab_shaders can be created in advance by another user, who then reads or replaces the files DXC writes.
	// The parent is the user's cache folder when there is one, else the temp folder. Empty path when it cannot be made.
	fs::path MakePrivateDirectory(const char* prefix)
	{
		fs::path parent;

		if (const char* cacheHome = std::getenv("XDG_CACHE_HOME"); cacheHome != nullptr && cacheHome[0] == '/')
		{
			parent = fs::path(cacheHome) / "prismlab";
		}
		else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] == '/')
		{
			parent = fs::path(home) / ".cache" / "prismlab";
		}

		std::error_code ec;
		const bool isParentEmpty = parent.empty();

		if (!isParentEmpty)
		{
			fs::create_directories(parent, ec);
		}

		if (isParentEmpty || ec)
		{
			// mkdtemp keeps the new folder private even in a shared temp folder
			parent = fs::temp_directory_path(ec);

			const bool hasTempError = static_cast<bool>(ec);
			const bool isTempParentEmpty = parent.empty();
			const bool isTempUnavailable = hasTempError || isTempParentEmpty;

			if (isTempUnavailable)
			{
				// No cache and no temp folder (no HOME and no TMPDIR): never fall back to a folder in the working directory.
				return fs::path();
			}
		}

		std::string pattern = (parent / (std::string(prefix) + "XXXXXX")).string();

		return mkdtemp(pattern.data()) != nullptr ? fs::path(pattern) : fs::path();
	}
#endif

	// The platform file functions take UTF-8; fs::path::string() is the ANSI code page on Windows, which breaks a folder with
	// a non-ASCII name (for example a user profile folder whose name has an umlaut).
	std::string PlatformPath(const fs::path& path)
	{
		const std::u8string utf8 = path.u8string();

		return std::string(utf8.begin(), utf8.end());
	}

	bool WriteFileContents(const fs::path& path, const void* data, size_t size)
	{
		const std::string utf8Path = PlatformPath(path);
		const std::span<const u8> bytes(static_cast<const u8*>(data), size);

		return platform::WriteFileAtomically(utf8Path.c_str(), bytes) == platform::PlatformStatus::OK;
	}

	std::string Hex(u64 v)
	{
		char buffer[20];
		std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(v));

		return buffer;
	}

	const char* Extension(material::ShaderTarget target)
	{
		return target == material::ShaderTarget::DXIL ? ".dxil" : ".spv";
	}

	// A ShaderKey and a target as the ordered key of the result table.
	using ResultKey = std::tuple<material::ShaderRequester, u64, u32, material::ShaderTarget>;

	ResultKey MakeResultKey(const material::ShaderKey& key, material::ShaderTarget target)
	{
		return { key.m_Requester, key.m_Material, key.m_Part, target };
	}

	struct ResultKeyHash
	{
		u64 operator()(const ResultKey& key) const
		{
			const core::IntegerHash mix;
			const u64 small =
				(static_cast<u64>(std::get<0>(key)) << 40) | (static_cast<u64>(std::get<3>(key)) << 32) | std::get<2>(key);

			return mix(std::get<1>(key) ^ mix(small));
		}
	};

	// Compiled blobs are immutable once cached: a cache entry shares one allocation with whoever holds it.
	using SharedBlob = std::shared_ptr<const std::vector<u8>>;

	struct ResultSlot
	{
		material::ShaderResult m_Result;
		u64 m_Ticket = 0; // latest request
		std::shared_ptr<std::atomic<bool>> m_IsCancelRequested;
	};

	struct CompileJob
	{
		u64 m_Ticket = 0;
		material::ShaderRequest m_Request;
		u64 m_Hash = 0;
		std::shared_ptr<std::atomic<bool>> m_Cancel;
	};
} // namespace

namespace material
{

	struct ShaderService
	{
		ShaderServiceDesc m_Desc;
		PackagedShaderReader m_PackagedReader = nullptr;
		std::string m_DXCPath;
		DXCLibrary* m_Library = nullptr; // in-process DXC, null = child processes
		std::string m_LibraryError; // why m_Library is null when it was requested
		std::string m_DXCIdentity; // size and content hash of the DXC binary: part of every cache key
		// set when a compile shows that this DXC cannot write SPIR-V (the Windows SDK's dxc): SPIR-V then goes to glslang
		std::atomic<bool> m_IsDXCWithoutSPIRV = false;
		// size and content hash of the dxil.dll that signs, empty = none: part of every DXIL key
		std::string m_SignerIdentity;
		fs::path m_WorkDirectory;
		// made by this service with mkdtemp: removed again in ShaderServiceDestroy
		bool m_OwnsWorkDirectory = false;
		mutable std::mutex m_Mutex;
		core::FlatMap<ResultKey, ResultSlot, ResultKeyHash> m_Slots;
		core::FlatMap<u64, SharedBlob> m_MemoryCache;
		// compiles run on its blocking lane (SubmitBlocking); null = inline on the caller
		jobs::JobSystem* m_Jobs = nullptr;
		jobs::Counter m_Pending; // compiles submitted and not finished
		ShaderServiceStats m_Stats;
		u64 m_NextTicket = 1;
		// one count for all slots: a ShaderResult::m_Revision names one result of one key
		u64 m_NextRevision = 1;
		// random per service: temporary file names must differ between processes sharing the work folder
		u64 m_InstanceId = 0;
	};

} // namespace material

namespace
{

	// What one compile job produced, handed from the compile step to the cache and result steps.
	struct CompileOutcome
	{
		bool m_IsOk = false;
		bool m_IsCancelled = false;
		std::string m_Message;
		std::vector<u8> m_Blob;
		f32 m_CompileMilliseconds = 0.0f;
	};

	// The scratch files of one job.
	struct CompileFiles
	{
		fs::path m_Source;
		fs::path m_Output;
		fs::path m_ErrorLog;
		fs::path m_ConsoleLog; // DXC's stdout and stderr
	};

	using CompileClock = std::chrono::steady_clock;

	static f32 MillisecondsSince(CompileClock::time_point start)
	{
		return std::chrono::duration<f32, std::milli>(CompileClock::now() - start).count();
	}

	static void CompileInProcess
	(
		material::ShaderService& service,
		CompileJob& job,
		CompileOutcome& outcome,
		CompileClock::time_point compileStart
	)
	{
		if (job.m_Cancel->load())
		{
			// a running in-process compile cannot be stopped; one not started yet is skipped
			outcome.m_IsCancelled = true;
		}
		else
		{
			material::DXCCompileOutput compiled = DXCCompileInProcess(*service.m_Library, job.m_Request);
			outcome.m_IsOk = compiled.m_IsOk;
			outcome.m_Blob = std::move(compiled.m_Blob);
			outcome.m_Message = std::move(compiled.m_Message);
			outcome.m_IsCancelled = job.m_Cancel->load();
		}

		outcome.m_CompileMilliseconds = MillisecondsSince(compileStart);
	}

	static void CompileWithGlslangStep(CompileJob& job, CompileOutcome& outcome, CompileClock::time_point compileStart)
	{
		if (!job.m_Cancel->load())
		{
			material::GlslangCompileOutput compiled = CompileGlslang(job.m_Request);
			outcome.m_IsOk = compiled.m_IsOk;
			outcome.m_Blob = std::move(compiled.m_Blob);
			outcome.m_Message = std::move(compiled.m_Message);
		}

		outcome.m_IsCancelled = job.m_Cancel->load();
		outcome.m_CompileMilliseconds = MillisecondsSince(compileStart);
	}

	// Reads what the DXC child left behind: the blob when it succeeded, else the error text.
	static void ReadDXCProcessResult
	(
		const std::string& dxcPath,
		const CompileFiles& files,
		const ProcessResult& processResult,
		CompileOutcome& outcome
	)
	{
		std::string text;
		outcome.m_IsCancelled = processResult.m_WasCanceled;

		if (!processResult.m_HasStarted)
		{
			outcome.m_Message = "cannot start " + dxcPath;

			return;
		}

		const bool isCleanExit = processResult.m_ExitCode == 0 && !processResult.m_WasCanceled;
		bool isOutputRead = false;

		if (isCleanExit)
		{
			isOutputRead = platform::TryReadWholeFile(PlatformPath(files.m_Output).c_str(), text);
		}

		if (isOutputRead)
		{
			outcome.m_Blob.assign(text.begin(), text.end());
			outcome.m_IsOk = true;

			return;
		}

		// A missing log leaves the message empty; the fallback text below covers that.
		static_cast<void>(platform::TryReadWholeFile(PlatformPath(files.m_ErrorLog).c_str(), outcome.m_Message));

		if (outcome.m_Message.empty())
		{
			outcome.m_Message = "dxc exited with code " + std::to_string(processResult.m_ExitCode);
		}

		std::string consoleText;
		const bool isConsoleRead = platform::TryReadWholeFile(PlatformPath(files.m_ConsoleLog).c_str(), consoleText);
		const bool hasConsoleText = !consoleText.empty();

		if (isConsoleRead && hasConsoleText)
		{
			// what DXC printed (file errors go here, not to -Fe)
			outcome.m_Message += "\n" + consoleText;
		}
	}

	static void CompileWithDXCProcess
	(
		material::ShaderService& service,
		CompileJob& job,
		const CompileFiles& files,
		CompileOutcome& outcome,
		CompileClock::time_point compileStart
	)
	{
		const material::ShaderRequest& request = job.m_Request;
		std::vector<std::string> args =
		{
			service.m_DXCPath,
			"-nologo",
			"-HV",
			"2021",
			"-T",
			request.m_Profile,
			"-E",
			request.m_EntryPoint,
			"-Fo",
			PlatformPath(files.m_Output),
			"-Fe",
			PlatformPath(files.m_ErrorLog),
		};

		if (request.m_Target == material::ShaderTarget::SPIRV)
		{
			args.push_back("-spirv");
			args.push_back("-fspv-target-env=vulkan1.1");
		}

		args.push_back(PlatformPath(files.m_Source));
		const ProcessResult processResult = RunProcess(args, *job.m_Cancel, files.m_ConsoleLog, service.m_Desc.m_DxilFolder);

		outcome.m_CompileMilliseconds = MillisecondsSince(compileStart);
		ReadDXCProcessResult(service.m_DXCPath, files, processResult, outcome);
	}

	// The most blobs the memory cache keeps; one more empties it (a plain bound: the next Submit of a text reads the disk
	// cache or recompiles). One blob per distinct HLSL text would otherwise grow for the whole session.
	constexpr u64 MEMORY_CACHE_MAX_ENTRIES = 512;

	// Called with the service mutex held, before an insert into m_MemoryCache: a full cache is emptied for a new key (a key
	// already there is only refreshed and keeps the others).
	static void BoundMemoryCache(material::ShaderService& service, u64 newKey)
	{
		const bool isNewKey = !service.m_MemoryCache.Contains(newKey);
		const bool isFull = service.m_MemoryCache.Size() >= MEMORY_CACHE_MAX_ENTRIES;

		if (isNewKey && isFull)
		{
			service.m_MemoryCache.Clear();
		}
	}

	// Keeps a successful blob: in memory for every later Submit, and on disk when a cache folder is set.
	static void CacheCompiledBlob(material::ShaderService& service, const CompileJob& job, const std::vector<u8>& blob)
	{
		{
			// Memory first, so a Submit of the same text from now on never looks at the disk copy being written.
			// The copy is made before the lock is taken.
			SharedBlob shared = std::make_shared<const std::vector<u8>>(blob);
			std::lock_guard<std::mutex> lock(service.m_Mutex);
			// useful even when superseded: the user may go back to this graph
			BoundMemoryCache(service, job.m_Hash);
			service.m_MemoryCache.FindOrInsert(job.m_Hash) = std::move(shared);
		}

		if (!service.m_Desc.m_CacheDirectory.empty())
		{
			// WriteFileContents is atomic (a temporary file beside the target, then a rename on the same volume), so another
			// process sharing the cache folder reads either no file or a whole one, never a half-written blob. Writing into
			// the work directory and renaming across would fail silently when it is on another volume than the cache.
			const fs::path cached =
				PathFromUTF8(service.m_Desc.m_CacheDirectory) / (Hex(job.m_Hash) + Extension(job.m_Request.m_Target));

			// The disk copy is a compressed frame (Source/Compression, zstd); the memory cache keeps the plain blob.
			std::vector<u8> packed;

			const bool isCompressed = compress::Compress(blob.data(), blob.size(), {}, packed) == compress::Status::OK;

			if (isCompressed)
			{
				WriteFileContents(cached, packed.data(), packed.size());
			}
		}
	}

	// Stores the outcome in the job's result slot unless the job was cancelled or superseded.
	static void PublishCompileResult(material::ShaderService& service, const CompileJob& job, CompileOutcome& outcome)
	{
		std::lock_guard<std::mutex> lock(service.m_Mutex);
		ResultSlot& slot = service.m_Slots.FindOrInsert(MakeResultKey(job.m_Request.m_Key, job.m_Request.m_Target));

		if (outcome.m_IsCancelled || slot.m_Ticket != job.m_Ticket)
		{
			++service.m_Stats.m_Cancelled;

			return;
		}

		// both outcomes below change the result
		slot.m_Result.m_Revision = service.m_NextRevision++;

		if (outcome.m_IsOk)
		{
			++service.m_Stats.m_Compiled;
			slot.m_Result.m_State = material::ShaderState::READY;
			slot.m_Result.m_Blob = std::move(outcome.m_Blob);
			slot.m_Result.m_Hash = job.m_Hash;
			slot.m_Result.m_Error.clear();
			slot.m_Result.m_IsFromCache = false;
			slot.m_Result.m_CompileMilliseconds = outcome.m_CompileMilliseconds;
		}
		else
		{
			++service.m_Stats.m_Failed;
			slot.m_Result.m_State = material::ShaderState::FAILED; // the blob stays: last known good
			slot.m_Result.m_Error = outcome.m_Message;
		}
	}

	// What a DXC built without SPIR-V answers to -spirv.
	constexpr const char* NO_SPIRV_MESSAGE = "SPIR-V CodeGen not available";

	static bool CanUseGlslang(material::ShaderTarget target)
	{
		const bool isGlslangBuilt = material::IsGlslangBuilt();

		return target == material::ShaderTarget::SPIRV && isGlslangBuilt;
	}

	// When DXC turns out to be built without SPIR-V, glslang compiles this request, and later SPIR-V requests skip DXC.
	static void RetryWithoutDXC
	(
		material::ShaderService& service,
		CompileJob& job,
		CompileOutcome& outcome,
		CompileClock::time_point compileStart
	)
	{
		const bool isSPIRVMissing = !outcome.m_IsOk && outcome.m_Message.find(NO_SPIRV_MESSAGE) != std::string::npos;
		const bool hasOtherCompiler = CanUseGlslang(job.m_Request.m_Target);

		if (isSPIRVMissing && hasOtherCompiler)
		{
			service.m_IsDXCWithoutSPIRV = true;
			outcome = {};
			CompileWithGlslangStep(job, outcome, compileStart);
		}
	}

	void RunCompileJob(material::ShaderService& service, CompileJob& job)
	{
		const material::ShaderRequest& request = job.m_Request;
		// Hash + instance + ticket: the ticket restarts at 1 in every process, so without the instance id two processes
		// compiling the same text would write, read and delete the same files.
		const std::string stem = Hex(job.m_Hash) + "_" + Hex(service.m_InstanceId) + "_" + std::to_string(job.m_Ticket);

		CompileFiles files;
		files.m_Source = service.m_WorkDirectory / (stem + ".hlsl");
		files.m_Output = service.m_WorkDirectory / (stem + Extension(request.m_Target));
		files.m_ErrorLog = service.m_WorkDirectory / (stem + ".log");
		files.m_ConsoleLog = service.m_WorkDirectory / (stem + ".out");

		CompileOutcome outcome;
		const auto compileStart = CompileClock::now();
		const bool isDXCMissing = service.m_DXCPath.empty();
		const bool isSPIRVMissing = isDXCMissing || service.m_IsDXCWithoutSPIRV;
		const bool canUseGlslang = CanUseGlslang(request.m_Target);

		if (isSPIRVMissing && canUseGlslang)
		{
			CompileWithGlslangStep(job, outcome, compileStart);
		}
		else if (service.m_Library)
		{
			CompileInProcess(service, job, outcome, compileStart);
		}
		else if (isDXCMissing)
		{
			outcome.m_Message = service.m_PackagedReader != nullptr
				? "Preview shader is not packaged.\nDXC is unavailable on this device."
				: "DXC not found: set PRISMLAB_DXC to dxc, or VULKAN_SDK to the Vulkan SDK folder (Docs/BUILDING.md)";
		}
		else if (service.m_WorkDirectory.empty())
		{
			outcome.m_Message = "no folder for shader files: the cache and temp folders are unavailable (set TMPDIR)";
		}
		else if (!WriteFileContents(files.m_Source, request.m_Hlsl.data(), request.m_Hlsl.size()))
		{
			outcome.m_Message = "cannot write " + UTF8Generic(files.m_Source);
		}
		else
		{
			CompileWithDXCProcess(service, job, files, outcome, compileStart);
		}

		RetryWithoutDXC(service, job, outcome, compileStart);

		// only the child-process path writes files; the in-process and glslang paths and the early failures write none
		const bool hasWorkDirectory = !service.m_WorkDirectory.empty();
		const bool hasUsedFiles = !service.m_Library && !isDXCMissing && hasWorkDirectory;

		if (hasUsedFiles)
		{
			std::error_code ec;
			fs::remove(files.m_Source, ec);
			fs::remove(files.m_Output, ec);
			fs::remove(files.m_ErrorLog, ec);
			fs::remove(files.m_ConsoleLog, ec);
		}

		if (outcome.m_IsOk)
		{
			CacheCompiledBlob(service, job, outcome.m_Blob);
		}

		PublishCompileResult(service, job, outcome);
	}

	// The body of one blocking job: skip a superseded request, else run DXC. Owns and frees `job`.
	void RunQueuedCompile(material::ShaderService* service, CompileJob* job)
	{
		if (job->m_Cancel->load())
		{
			std::lock_guard<std::mutex> lock(service->m_Mutex);
			++service->m_Stats.m_Cancelled;
		}
		else
		{
			RunCompileJob(*service, *job);
		}

		delete job;
	}

	std::string EnvironmentVariable(const char* name)
	{
#ifdef _WIN32
		// The wide environment, converted: the narrow one is in the ANSI code page.
		const std::wstring wideName = WideFromUTF8(name);
		const DWORD length = GetEnvironmentVariableW(wideName.c_str(), nullptr, 0);

		if (length == 0)
		{
			return {};
		}

		std::wstring value(length, L'\0');
		const DWORD written = GetEnvironmentVariableW(wideName.c_str(), value.data(), length);

		return UTF8FromWide(value.data(), written);
#else
		const char* v = std::getenv(name);

		return v ? v : "";
#endif
	}

	bool IsFile(const fs::path& p)
	{
		std::error_code ec;

		return fs::is_regular_file(p, ec);
	}

	// Size and content hash of a file: what tells one build of a binary from another in a cache key. The write time is not
	// used: a restored or copied file, or a build within the same second, can have the size and time of the old one, and its
	// stale blobs would still match. Read once per service; a missing or unreadable file gives an empty text.
	std::string FileIdentity(const fs::path& path)
	{
		if (!IsFile(path))
		{
			return {};
		}

		std::vector<u8> bytes;

		if (platform::ReadWholeFile(PlatformPath(path).c_str(), bytes) != platform::PlatformStatus::OK)
		{
			return {};
		}

		return std::to_string(bytes.size()) + ":" + Hex(core::HashBytes64(bytes.data(), bytes.size()));
	}

#ifndef _WIN32
	// The library dxc loads: from the first LD_LIBRARY_PATH folder that has it, else from a folder beside the one of dxc (lib
	// in the SDK and release archives, lib64 or a multiarch folder in a distribution). A link to dxc is followed first.
	std::string CompilerLibraryIdentity(const fs::path& dxcPath)
	{
		std::error_code error;
		const fs::path real = fs::canonical(dxcPath, error);
		const fs::path prefix = (error ? dxcPath : real).parent_path().parent_path();
		std::vector<fs::path> folders;
		std::stringstream loaderPath(EnvironmentVariable("LD_LIBRARY_PATH"));

		for (std::string entry; std::getline(loaderPath, entry, ':');)
		{
			folders.emplace_back(PathFromUTF8(entry));
		}

		for (const char* folder : { "lib", "lib64", "lib/x86_64-linux-gnu", "lib/aarch64-linux-gnu" })
		{
			folders.push_back(prefix / folder);
		}

		for (const fs::path& folder : folders)
		{
			std::string identity = FileIdentity(folder / "libdxcompiler.so");

			if (!identity.empty())
			{
				return identity;
			}
		}

		return {};
	}
#endif

	// The dxc inside the SDK's Bin or bin folder, or "" when it is in neither.
	std::string FindDXCInSDK(const std::string& sdk, const char* exe)
	{
		for (const char* bin : { "Bin", "bin" })
		{
			const fs::path candidate = PathFromUTF8(sdk) / bin / exe;

			if (IsFile(candidate))
			{
				return UTF8Generic(candidate);
			}
		}

		return "";
	}

	// The dxc inside one PATH entry, the text of `path` from `begin` to `end`, or "" for an empty entry or no dxc.
	// An entry that is not a full path (".", "bin") would start a program out of whatever folder is current: it is skipped.
	std::string FindDXCInPathEntry(const std::string& path, size_t begin, size_t end, const char* exe)
	{
		if (end <= begin)
		{
			return "";
		}

		const fs::path folder = PathFromUTF8(path.substr(begin, end - begin));

		if (!folder.is_absolute())
		{
			return "";
		}

		const fs::path candidate = folder / exe;

		if (!IsFile(candidate))
		{
			return "";
		}

		return UTF8Generic(candidate);
	}
} // namespace

namespace material
{

	std::string FindDxilFolder()
	{
#ifdef _WIN32
		constexpr const char* DXIL_SUBFOLDER = "Redist/D3D/x64"; // inside a Windows Kits 10 root
		std::vector<fs::path> roots;

		if (const std::string sdkDirectory = EnvironmentVariable("WindowsSdkDir"); !sdkDirectory.empty())
		{
			roots.emplace_back(PathFromUTF8(sdkDirectory));
		}

		// The wide call: the Windows SDK folder can hold a character the ANSI code page lacks.
		wchar_t registryRoot[MAX_PATH] = {};
		DWORD registryRootSize = sizeof(registryRoot);

		if (RegGetValueW
		(
			HKEY_LOCAL_MACHINE,
			L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots",
			L"KitsRoot10",
			RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY,
			nullptr,
			registryRoot,
			&registryRootSize
		) == ERROR_SUCCESS)
		{
			roots.emplace_back(registryRoot);
		}

		if (const std::string programFiles = EnvironmentVariable("ProgramFiles(x86)"); !programFiles.empty())
		{
			roots.emplace_back(PathFromUTF8(programFiles) / "Windows Kits" / "10");
		}

		// PRISMLAB_DXIL_DIR names the folder holding dxil.dll itself (for a Windows SDK in a non-standard place); it wins.
		const std::string explicitFolder = EnvironmentVariable("PRISMLAB_DXIL_DIR");
		const bool isUsableFolder = !explicitFolder.empty() && IsFile(PathFromUTF8(explicitFolder) / "dxil.dll");

		if (isUsableFolder)
		{
			return explicitFolder;
		}

		for (const fs::path& root : roots)
		{
			const fs::path folder = root / DXIL_SUBFOLDER;

			if (IsFile(folder / "dxil.dll"))
			{
				return UTF8Generic(folder);
			}
		}
#endif
		return {};
	}

	std::string FindDXC()
	{
#ifdef _WIN32
		const char* exe = "dxc.exe";
		const char separator = ';';
#else
		const char* exe = "dxc";
		const char separator = ':';
#endif
		const std::string explicitPath = EnvironmentVariable("PRISMLAB_DXC");
		const bool isUsablePath = !explicitPath.empty() && IsFile(PathFromUTF8(explicitPath));

		if (isUsablePath)
		{
			return UTF8Generic(PathFromUTF8(explicitPath));
		}

		if (const std::string sdk = EnvironmentVariable("VULKAN_SDK"); !sdk.empty())
		{
			const std::string sdkDXC = FindDXCInSDK(sdk, exe);

			if (!sdkDXC.empty())
			{
				return sdkDXC;
			}
		}

		const std::string path = EnvironmentVariable("PATH");
		size_t begin = 0;

		while (begin <= path.size())
		{
			size_t end = path.find(separator, begin);

			if (end == std::string::npos)
			{
				end = path.size();
			}

			const std::string entryDXC = FindDXCInPathEntry(path, begin, end, exe);

			if (!entryDXC.empty())
			{
				return entryDXC;
			}

			begin = end + 1;
		}

		return "";
	}

	// The dxcompiler.dll a release archive keeps beside the program, for a machine without DXC. m_DXCPath stays empty: there
	// is no dxc to start, and SPIR-V stays with glslang because not every dxcompiler.dll can write it.
	static void LoadPackagedCompiler(material::ShaderService& service, const ShaderServiceDesc& desc)
	{
		const fs::path folder = PathFromUTF8(desc.m_PackagedCompilerFolder);
		const fs::path library = folder / "dxcompiler.dll";
		const bool isPackaged = !folder.empty() && IsFile(library);

		if (!isPackaged)
		{
			service.m_LibraryError = "DXC not found";

			return;
		}

		// DXCLibraryLoad takes the path of dxc and loads the library beside it.
		service.m_Library = DXCLibraryLoad(UTF8Generic(folder / "dxc.exe"), desc.m_DxilFolder, &service.m_LibraryError);

		if (service.m_Library != nullptr)
		{
			service.m_DXCIdentity = FileIdentity(library);
		}
	}

	material::ShaderService* ShaderServiceCreate(const ShaderServiceDesc& desc, jobs::JobSystem* jobSystem)
	{
		material::ShaderService* service = new material::ShaderService();
		{
			std::random_device entropy;
			service->m_InstanceId = (static_cast<u64>(entropy()) << 32) ^ entropy();
		}
		service->m_Desc = desc;
		service->m_Jobs = jobSystem;
		service->m_DXCPath = desc.m_DXCPath.empty() ? FindDXC() : desc.m_DXCPath;

		const bool hasDXCPath = !service->m_DXCPath.empty();

		if (desc.m_UseInProcessCompiler && hasDXCPath)
		{
			service->m_Library = DXCLibraryLoad(service->m_DXCPath, desc.m_DxilFolder, &service->m_LibraryError);
		}
		else if (desc.m_UseInProcessCompiler)
		{
			LoadPackagedCompiler(*service, desc);
		}

		std::error_code ec;

		if (!service->m_DXCPath.empty())
		{
			const fs::path dxcPath = PathFromUTF8(service->m_DXCPath);
			service->m_DXCIdentity = FileIdentity(dxcPath);

			// dxc is a front end: the compiler is the library it loads. That library (some 20 MB) is read for the key only when
			// there is a disk cache, because only that outlives a run.
			if (!desc.m_CacheDirectory.empty())
			{
#ifdef _WIN32
				service->m_DXCIdentity += "/" + FileIdentity(dxcPath.parent_path() / "dxcompiler.dll");
#else
				service->m_DXCIdentity += "/" + CompilerLibraryIdentity(dxcPath);
#endif
			}
		}

		// The signer: dxil.dll of the folder handed to the compiler, else the one beside dxc or beside the packaged library.
		fs::path signerFolder = PathFromUTF8(desc.m_DxilFolder);

		if (signerFolder.empty())
		{
			signerFolder =
				hasDXCPath
					? PathFromUTF8(service->m_DXCPath).parent_path()
					: PathFromUTF8(desc.m_PackagedCompilerFolder);
		}

		if (!signerFolder.empty())
		{
			service->m_SignerIdentity = FileIdentity(signerFolder / "dxil.dll");
		}

		if (!desc.m_CacheDirectory.empty())
		{
			fs::create_directories(PathFromUTF8(desc.m_CacheDirectory), ec);
			service->m_WorkDirectory = PathFromUTF8(desc.m_CacheDirectory) / "tmp";
		}
		else
		{
#ifdef _WIN32
			// %TEMP% is per user
			const fs::path tempFolder = fs::temp_directory_path(ec);

			const bool hasTempError = static_cast<bool>(ec);
			const bool isTempFolderEmpty = tempFolder.empty();
			const bool isTempAvailable = !hasTempError && !isTempFolderEmpty;

			if (isTempAvailable)
			{
				service->m_WorkDirectory = tempFolder / "prismlab_shaders";
			}
#else
			service->m_WorkDirectory = MakePrivateDirectory("prismlab_shaders_");
			service->m_OwnsWorkDirectory = true;
#endif
		}

		// An empty work folder stays empty: a compile that needs files fails with an explicit message (RunCompileJob).
		if (!service->m_WorkDirectory.empty())
		{
			fs::create_directories(service->m_WorkDirectory, ec);
		}

		return service;
	}

	void ShaderServiceDestroy(material::ShaderService* service)
	{
		if (!service)
		{
			return;
		}

		{
			std::lock_guard<std::mutex> lock(service->m_Mutex);
			service->m_Slots.ForEach
			(
				[](const ResultKey&, ResultSlot& slot)
				{
					if (slot.m_IsCancelRequested)
					{
						// queued compiles are skipped, running DXC processes end at the next poll
						slot.m_IsCancelRequested->store(true);
					}
				}
			);
		}
		if (service->m_Jobs != nullptr)
		{
			// every submitted job holds a pointer to the service
			jobs::Wait(*service->m_Jobs, service->m_Pending);
		}

		DXCLibraryUnload(service->m_Library);

		const bool hasWorkDirectory = !service->m_WorkDirectory.empty();

		if (service->m_OwnsWorkDirectory && hasWorkDirectory)
		{
			std::error_code ec;
			fs::remove_all(service->m_WorkDirectory, ec);
		}

		delete service;
	}

	const std::string& DXCPath(const material::ShaderService& service)
	{
		return service.m_DXCPath;
	}

	bool IsInProcess(const material::ShaderService& service, std::string* reason)
	{
		if (reason)
		{
			*reason = service.m_LibraryError;
		}

		return service.m_Library != nullptr;
	}

	u32 InProcessInstanceCount(const material::ShaderService& service)
	{
		return service.m_Library ? DXCInstanceCount(*service.m_Library) : 0;
	}

	double MeasureDXCStartup(const std::string& dxcPath)
	{
		if (dxcPath.empty())
		{
			return -1.0;
		}

		std::error_code ec;
#ifdef _WIN32
		const fs::path sink = fs::temp_directory_path(ec) / "prismlab_dxc_startup.txt";
#else
		const fs::path sinkDirectory = MakePrivateDirectory("prismlab_dxc_startup_");

		if (sinkDirectory.empty())
		{
			return -1.0;
		}

		const fs::path sink = sinkDirectory / "output.txt";
#endif
		const std::atomic<bool> neverCancel{ false };
		const auto start = std::chrono::steady_clock::now();
		const ProcessResult result = RunProcess({ dxcPath, "-?" }, neverCancel, sink);
		const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

		fs::remove(sink, ec);
#ifndef _WIN32
		fs::remove(sinkDirectory, ec);
#endif
		return result.m_HasStarted && result.m_ExitCode == 0 ? milliseconds : -1.0;
	}

	u64 ShaderHash(const material::ShaderService& service, const material::ShaderRequest& r)
	{
		// The key is the chain of every input: DXC identity, how it is called (in process or as a child), target, the DXIL
		// signer, profile, entry point and the HLSL text (XXH3, seeded with the previous hash).
		u64 hash = core::HashBytes64(service.m_DXCIdentity.data(), service.m_DXCIdentity.size());
		const u8 isInProcess = service.m_Library != nullptr ? 1 : 0;
		hash = core::HashBytes64(&isInProcess, 1, hash);

		// Part of every SPIR-V key, also with a DXC: whether that one can write SPIR-V is known only after a compile, and the
		// key of a request must not change then.
		if (CanUseGlslang(r.m_Target))
		{
			static const std::string identity = material::GlslangVersionText() + "-vulkan1.1-combined-v1";
			hash = core::HashBytes64(identity.data(), identity.size(), hash);
		}

		const u8 target = static_cast<u8>(r.m_Target);
		hash = core::HashBytes64(&target, 1, hash);

		if (r.m_Target == material::ShaderTarget::DXIL)
		{
			hash = core::HashBytes64(service.m_SignerIdentity.data(), service.m_SignerIdentity.size(), hash);
		}

		hash = core::HashBytes64(r.m_Profile.data(), r.m_Profile.size(), hash);
		hash = core::HashBytes64(r.m_EntryPoint.data(), r.m_EntryPoint.size(), hash);

		return core::HashBytes64(r.m_Hlsl.data(), r.m_Hlsl.size(), hash);
	}

	void SetPackagedShaderReader(material::ShaderService& service, PackagedShaderReader reader)
	{
		service.m_PackagedReader = reader;
	}

	// Called after a memory-cache miss: a packaged blob wins, else the disk copy.
	// Null when there is nothing to publish. `isPackaged` tells which kind was found.
	static SharedBlob LoadReusableBlob
	(
		material::ShaderService& service,
		const material::ShaderRequest& request,
		u64 hash,
		bool& isPackaged
	)
	{
		std::string diskBlob;
		std::vector<u8> packagedData;
		std::vector<u8> packagedBlob;

		if (service.m_PackagedReader != nullptr)
		{
			const bool isPackagedRead = service.m_PackagedReader(PortableShaderCacheName(request).c_str(), packagedData);

			if (isPackagedRead)
			{
				DecodePortableShader(request, packagedData, packagedBlob);
			}
		}

		isPackaged = !packagedBlob.empty();
		const fs::path diskPath = service.m_Desc.m_CacheDirectory.empty()
			? fs::path()
			: PathFromUTF8(service.m_Desc.m_CacheDirectory) / (Hex(hash) + Extension(request.m_Target));

		// The memory cache is checked under the lock; the disk read and the decompression run unlocked, and the result is
		// published only if no other thread cached the same hash meanwhile.
		if (isPackaged)
		{
			return std::make_shared<const std::vector<u8>>(std::move(packagedBlob));
		}

		const bool hasDiskPath = !diskPath.empty();

		if (!hasDiskPath)
		{
			return SharedBlob();
		}

		const bool isDiskRead = platform::TryReadWholeFile(PlatformPath(diskPath).c_str(), diskBlob, MAXIMUM_DISK_BLOB_BYTES);

		if (!isDiskRead)
		{
			return SharedBlob();
		}

		// A file that is not a valid frame (an uncompressed entry, a damaged file) counts as a miss and is rebuilt.
		std::vector<u8> plain;
		const compress::Status status = compress::Decompress(diskBlob.data(), diskBlob.size(), {}, plain);

		if (status != compress::Status::OK)
		{
			return SharedBlob();
		}

		return std::make_shared<const std::vector<u8>>(std::move(plain));
	}

	// Publishes `fresh`, supersedes the previous request of the key and fills the slot. Returns the job to run, or null
	// when the memory cache answered the request.
	static CompileJob* BeginCompileJob
	(
		material::ShaderService& service,
		const material::ShaderRequest& request,
		u64 hash,
		SharedBlob fresh,
		bool isPackaged,
		u64 ticket
	)
	{
		std::lock_guard<std::mutex> lock(service.m_Mutex);

		if (fresh)
		{
			// a packaged blob replaces a cached one; a disk blob only fills a gap (another thread may have published first)
			BoundMemoryCache(service, hash);
			SharedBlob& entry = service.m_MemoryCache.FindOrInsert(hash);

			if (!entry || isPackaged)
			{
				entry = std::move(fresh);
			}
		}

		ResultSlot& slot = service.m_Slots.FindOrInsert(MakeResultKey(request.m_Key, request.m_Target));

		// The ticket was taken before the disk read: a slower, earlier call must not supersede a newer request of the key.
		if (slot.m_Ticket > ticket)
		{
			return nullptr;
		}

		if (slot.m_IsCancelRequested)
		{
			slot.m_IsCancelRequested->store(true); // supersede the previous request
		}

		slot.m_Ticket = ticket;
		slot.m_IsCancelRequested = std::make_shared<std::atomic<bool>>(false);
		// a cache hit or COMPILING: the result changes either way
		slot.m_Result.m_Revision = service.m_NextRevision++;
		const SharedBlob* cached = service.m_MemoryCache.Find(hash);

		if (cached != nullptr && *cached)
		{
			++service.m_Stats.m_CacheHits;
			slot.m_Result.m_State = material::ShaderState::READY;
			slot.m_Result.m_Blob = **cached;
			slot.m_Result.m_Hash = hash;
			slot.m_Result.m_Error.clear();
			slot.m_Result.m_IsFromCache = true;
			slot.m_Result.m_CompileMilliseconds = 0.0f;

			return nullptr;
		}

		slot.m_Result.m_State = material::ShaderState::COMPILING;
		CompileJob* job = new CompileJob();
		job->m_Ticket = slot.m_Ticket;
		job->m_Request = request;
		job->m_Hash = hash;
		job->m_Cancel = slot.m_IsCancelRequested;

		return job;
	}

	void SubmitShader(material::ShaderService& service, const material::ShaderRequest& request)
	{
		const u64 hash = ShaderHash(service, request);
		u64 ticket = 0;
		bool isInMemory = false;
		{
			// Before the disk read, so the order of the tickets is the order of the calls.
			std::lock_guard<std::mutex> lock(service.m_Mutex);
			ticket = service.m_NextTicket++;
			isInMemory = service.m_MemoryCache.Contains(hash);
		}

		bool isPackaged = false;
		SharedBlob fresh;

		if (!isInMemory)
		{
			fresh = LoadReusableBlob(service, request, hash, isPackaged);
		}

		CompileJob* job = BeginCompileJob(service, request, hash, std::move(fresh), isPackaged, ticket);

		if (job == nullptr)
		{
			return;
		}

		// Queued after the lock is released: with no job system (or an inline one) the compile runs right here and takes the lock itself.
		material::ShaderService* const servicePointer = &service;

		if (service.m_Jobs != nullptr)
		{
			jobs::SubmitBlocking
			(
				*service.m_Jobs,
				"shader.compile",
				&service.m_Pending,
				[servicePointer, job]
				{
					RunQueuedCompile(servicePointer, job);
				}
			);
		}
		else
		{
			RunQueuedCompile(servicePointer, job);
		}
	}

	bool QueryShader
	(
		const material::ShaderService& service,
		const material::ShaderKey& key,
		material::ShaderTarget target,
		material::ShaderResult* out
	)
	{
		std::lock_guard<std::mutex> lock(service.m_Mutex);
		const ResultSlot* found = service.m_Slots.Find(MakeResultKey(key, target));

		if (found == nullptr)
		{
			*out = material::ShaderResult{};

			return false;
		}

		*out = found->m_Result;

		return true;
	}

	ShaderStatus QueryShaderStatus
	(
		const material::ShaderService& service,
		const material::ShaderKey& key,
		material::ShaderTarget target
	)
	{
		std::lock_guard<std::mutex> lock(service.m_Mutex);
		const ResultSlot* found = service.m_Slots.Find(MakeResultKey(key, target));

		if (found == nullptr)
		{
			return {};
		}

		const material::ShaderResult& result = found->m_Result;

		return
		{
			.m_State = result.m_State,
			.m_Hash = result.m_Hash,
			.m_Revision = result.m_Revision,
		};
	}

	void WaitIdle(material::ShaderService& service)
	{
		if (service.m_Jobs != nullptr)
		{
			jobs::Wait(*service.m_Jobs, service.m_Pending);
		}
	}

	ShaderServiceStats Stats(const material::ShaderService& service)
	{
		std::lock_guard<std::mutex> lock(service.m_Mutex);

		return service.m_Stats;
	}
} // namespace material
