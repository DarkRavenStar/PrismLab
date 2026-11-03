// source/material/shader_service.cpp
// DXC discovery, a cancellable child process, the worker pool, and the memory + disk shader cache.
// DXC runs as a separate process (no dxcompiler library linked): nothing to load into the editor, the same code on
// every OS, and a hung or slow compile can be terminated.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

#include <core/Hash.h>
#include <material/shader_service.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char** environ;
#endif

namespace material
{
namespace fs = std::filesystem;

namespace
{
constexpr u32 POLL_MS = 2; // how often a running DXC is checked for completion or cancellation

struct ProcessResult
{
    bool m_Started = false;
    bool m_Cancelled = false;
    int m_Exit = -1;
};

// Runs `args` (args[0] = program) with stdout and stderr written to `outputPath`; polls `cancel` and kills the child
// when set.
ProcessResult RunProcess(
    const std::vector<std::string>& args,
    const std::atomic<bool>& cancel,
    const fs::path& outputPath
)
{
    ProcessResult result;
#ifdef _WIN32
    std::string commandLine;
    for (const std::string& a : args)
    {
        commandLine += (commandLine.empty() ? "\"" : " \"") + a + "\"";
    }
    SECURITY_ATTRIBUTES inherit{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    const DWORD shareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE output = CreateFileA
    (
        outputPath.string().c_str(),
        GENERIC_WRITE,
        shareAll,
        &inherit,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (output == INVALID_HANDLE_VALUE)
    {
        output = nul;
    }
    // The child inherits only these handles. With plain bInheritHandles = TRUE it would inherit every inheritable
    // handle of this process, including a file another compile thread has open for writing at that moment (CRT fopen
    // handles are inheritable): that thread's DXC then fails to open its own source with a sharing violation for as
    // long as this child runs ("being used by another process", the intermittent material golden failure, 2026-11-02).
    HANDLE inherited[2] = { nul, output };
    const DWORD inheritedCount = output == nul ? 1u : 2u;
    SIZE_T listSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &listSize);
    std::vector<char> listStorage(listSize);
    LPPROC_THREAD_ATTRIBUTE_LIST list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(listStorage.data());
    const DWORD inheritedBytes = inheritedCount * sizeof(HANDLE);
    bool listOk = InitializeProcThreadAttributeList(list, 1, 0, &listSize) != FALSE;
    if (listOk)
    {
        const DWORD_PTR attribute = PROC_THREAD_ATTRIBUTE_HANDLE_LIST;
        listOk = UpdateProcThreadAttribute(list, 0, attribute, inherited, inheritedBytes, nullptr, nullptr) != FALSE;
    }
    STARTUPINFOEXA startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = nul;
    startup.StartupInfo.hStdOutput = output;
    startup.StartupInfo.hStdError = output;
    startup.lpAttributeList = listOk ? list : nullptr;
    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
    bool created = false;
    if (listOk)
    {
        LPSTARTUPINFOA info = &startup.StartupInfo;
        created = CreateProcessA
                  (
                      nullptr,
                      commandLine.data(),
                      nullptr,
                      nullptr,
                      TRUE,
                      flags,
                      nullptr,
                      nullptr,
                      info,
                      &process
                  ) != FALSE;
    }
    if (listOk)
    {
        DeleteProcThreadAttributeList(list);
    }
    if (!created)
    {
        if (output != nul)
        {
            CloseHandle(output);
        }
        CloseHandle(nul);
        return result;
    }
    result.m_Started = true;
    while (WaitForSingleObject(process.hProcess, POLL_MS) == WAIT_TIMEOUT)
    {
        if (cancel.load())
        {
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, INFINITE);
            result.m_Cancelled = true;
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    result.m_Exit = static_cast<int>(code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (output != nul)
    {
        CloseHandle(output);
    }
    CloseHandle(nul);
#else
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
    result.m_Started = true;
    int status = 0;
    while (waitpid(pid, &status, WNOHANG) == 0)
    {
        if (cancel.load())
        {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            result.m_Cancelled = true;
            break;
        }
        const timespec pause{ 0, static_cast<long>(POLL_MS) * 1000000L };
        nanosleep(&pause, nullptr);
    }
    result.m_Exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    return result;
}

bool ReadFileContents(const fs::path& path, std::string& out)
{
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f)
    {
        return false;
    }
    out.clear();
    char buffer[16384];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0)
    {
        out.append(buffer, got);
    }
    std::fclose(f);
    return true;
}

bool WriteFileContents(const fs::path& path, const void* data, size_t size)
{
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f)
    {
        return false;
    }
    const bool ok = std::fwrite(data, 1, size, f) == size;
    return std::fclose(f) == 0 && ok;
}

std::string Hex(u64 v)
{
    char buffer[20];
    std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(v));
    return buffer;
}

const char* Extension(ShaderTarget target)
{
    return target == ShaderTarget::DXIL ? ".dxil" : ".spv";
}

using SlotKey = std::pair<u64, u8>;

struct Slot
{
    ShaderResult m_Result;
    u64 m_Ticket = 0;  // latest request
    std::shared_ptr<std::atomic<bool>> m_Cancel;
};

struct Job
{
    u64 m_Ticket = 0;
    ShaderRequest m_Request;
    u64 m_Hash = 0;
    std::shared_ptr<std::atomic<bool>> m_Cancel;
};
}  // namespace

struct ShaderService
{
    ShaderServiceDesc m_Desc;
    std::string m_Dxc;
    std::string m_DxcIdentity;  // size and time of the DXC binary: part of every cache key
    fs::path m_WorkDir;
    mutable std::mutex m_Mutex;
    std::condition_variable m_Wake;
    std::condition_variable m_Idle;
    std::deque<Job> m_Queue;
    std::map<SlotKey, Slot> m_Slots;
    std::unordered_map<u64, std::vector<u8>> m_Memory;
    std::vector<std::thread> m_Threads;
    ShaderServiceStats m_Stats;
    u64 m_NextTicket = 1;
    u64 m_InstanceId =
        0;  // random per service: temporary file names must differ between processes sharing the work folder
    u32 m_Running = 0;
    bool m_Stop = false;
};

namespace
{
void CompileJob(ShaderService& s, Job& job)
{
    const ShaderRequest& r = job.m_Request;
    // Hash + instance + ticket: the ticket restarts at 1 in every process, so without the instance id two processes
    // compiling the same text would write, read and delete the same files.
    const std::string stem = Hex(job.m_Hash) + "_" + Hex(s.m_InstanceId) + "_" + std::to_string(job.m_Ticket);
    const fs::path source = s.m_WorkDir / (stem + ".hlsl");
    const fs::path output = s.m_WorkDir / (stem + Extension(r.m_Target));
    const fs::path errors = s.m_WorkDir / (stem + ".log");
    const fs::path console = s.m_WorkDir / (stem + ".out");  // DXC's stdout and stderr
    bool ok = false;
    bool cancelled = false;
    std::string message;
    std::vector<u8> blob;
    if (s.m_Dxc.empty())
    {
        message = "DXC not found (set PRISMLAB_DXC or VULKAN_SDK)";
    }
    else if (!WriteFileContents(source, r.m_Hlsl.data(), r.m_Hlsl.size()))
    {
        message = "cannot write " + source.string();
    }
    else
    {
        std::vector<std::string> args = { s.m_Dxc, "-nologo", "-HV", "2021",          "-T",  r.m_Profile,
                                          "-E",    r.m_Entry, "-Fo", output.string(), "-Fe", errors.string() };
        if (r.m_Target == ShaderTarget::SPIRV)
        {
            args.push_back("-spirv");
            args.push_back("-fspv-target-env=vulkan1.1");
        }
        args.push_back(source.string());
        const ProcessResult p = RunProcess(args, *job.m_Cancel, console);
        std::string text;
        cancelled = p.m_Cancelled;
        if (!p.m_Started)
        {
            message = "cannot start " + s.m_Dxc;
        }
        else if (p.m_Exit == 0 && !p.m_Cancelled && ReadFileContents(output, text))
        {
            blob.assign(text.begin(), text.end());
            ok = true;
        }
        else
        {
            ReadFileContents(errors, message);
            if (message.empty())
            {
                message = "dxc exited with code " + std::to_string(p.m_Exit);
            }
            std::string consoleText;
            if (ReadFileContents(console, consoleText) && !consoleText.empty())
            {
                message += "\n" + consoleText;  // what DXC printed (file errors go here, not to -Fe)
            }
        }
    }
    std::error_code ec;
    fs::remove(source, ec);
    fs::remove(output, ec);
    fs::remove(errors, ec);
    fs::remove(console, ec);
    if (ok)
    {
        // Memory first, so a Submit of the same text from now on never looks at the disk copy being written.
        std::lock_guard<std::mutex> lock(s.m_Mutex);
        s.m_Memory[job.m_Hash] = blob;  // useful even when superseded: the user may go back to this graph
    }
    if (ok && !s.m_Desc.m_CacheDir.empty())
    {
        // Written under this job's own name, then renamed into place: another process sharing the cache folder reads
        // either no file or a whole one, never a half-written blob.
        const fs::path cached = fs::path(s.m_Desc.m_CacheDir) / (Hex(job.m_Hash) + Extension(r.m_Target));
        const fs::path partial = s.m_WorkDir / (stem + ".cache");
        if (WriteFileContents(partial, blob.data(), blob.size()))
        {
            fs::rename(partial, cached, ec);
            fs::remove(partial, ec);  // left over when the rename failed (another process placed the same blob first)
        }
    }

    std::lock_guard<std::mutex> lock(s.m_Mutex);
    Slot& slot = s.m_Slots[{ r.m_Key, static_cast<u8>(r.m_Target) }];
    if (cancelled || slot.m_Ticket != job.m_Ticket)
    {
        ++s.m_Stats.m_Cancelled;
        return;
    }
    if (ok)
    {
        ++s.m_Stats.m_Compiled;
        slot.m_Result.m_State = ShaderState::READY;
        slot.m_Result.m_Blob = std::move(blob);
        slot.m_Result.m_Hash = job.m_Hash;
        slot.m_Result.m_Error.clear();
        slot.m_Result.m_FromCache = false;
    }
    else
    {
        ++s.m_Stats.m_Failed;
        slot.m_Result.m_State = ShaderState::FAILED;  // the blob stays: last known good
        slot.m_Result.m_Error = message;
    }
}

void WorkerLoop(ShaderService& s)
{
    std::unique_lock<std::mutex> lock(s.m_Mutex);
    while (true)
    {
        s.m_Wake.wait
        (
            lock,
            [&]
            {
                return s.m_Stop || !s.m_Queue.empty();
            }
        );
        if (s.m_Stop)
        {
            return;
        }
        Job job = std::move(s.m_Queue.front());
        s.m_Queue.pop_front();
        if (job.m_Cancel->load())
        {
            ++s.m_Stats.m_Cancelled;
            if (s.m_Queue.empty() && s.m_Running == 0)
            {
                s.m_Idle.notify_all();
            }
            continue;
        }
        ++s.m_Running;
        lock.unlock();
        CompileJob(s, job);
        lock.lock();
        --s.m_Running;
        if (s.m_Queue.empty() && s.m_Running == 0)
        {
            s.m_Idle.notify_all();
        }
    }
}

std::string Env(const char* name)
{
    const char* v = std::getenv(name);
    return v ? v : "";
}

bool IsFile(const fs::path& p)
{
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}
}  // namespace

std::string FindDxc()
{
#ifdef _WIN32
    const char* exe = "dxc.exe";
    const char separator = ';';
#else
    const char* exe = "dxc";
    const char separator = ':';
#endif
    if (const std::string explicitPath = Env("PRISMLAB_DXC"); !explicitPath.empty() && IsFile(explicitPath))
    {
        return fs::path(explicitPath).generic_string();
    }
    if (const std::string sdk = Env("VULKAN_SDK"); !sdk.empty())
    {
        for (const char* bin : { "Bin", "bin" })
        {
            const fs::path candidate = fs::path(sdk) / bin / exe;
            if (IsFile(candidate))
            {
                return candidate.generic_string();
            }
        }
    }
    const std::string path = Env("PATH");
    size_t begin = 0;
    while (begin <= path.size())
    {
        size_t end = path.find(separator, begin);
        if (end == std::string::npos)
        {
            end = path.size();
        }
        if (end > begin)
        {
            const fs::path candidate = fs::path(path.substr(begin, end - begin)) / exe;
            if (IsFile(candidate))
            {
                return candidate.generic_string();
            }
        }
        begin = end + 1;
    }
#ifdef _WIN32
    // Newest installed Vulkan SDK: folder names are versions (1.4.321.1); compare them number by number.
    std::error_code ec;
    fs::path best;
    std::vector<int> bestVersion;
    for (const fs::directory_entry& entry : fs::directory_iterator("C:/VulkanSDK", ec))
    {
        const fs::path candidate = entry.path() / "Bin" / exe;
        if (!IsFile(candidate))
        {
            continue;
        }
        std::vector<int> version;
        const std::string name = entry.path().filename().string();
        for (size_t p = 0; p < name.size();)
        {
            version.push_back(std::atoi(name.c_str() + p));
            const size_t dot = name.find('.', p);
            p = dot == std::string::npos ? name.size() : dot + 1;
        }
        if (best.empty() || version > bestVersion)
        {
            best = candidate;
            bestVersion = version;
        }
    }
    if (!best.empty())
    {
        return best.generic_string();
    }
#endif
    return "";
}

ShaderService* ShaderServiceCreate(const ShaderServiceDesc& desc)
{
    ShaderService* s = new ShaderService();
    {
        std::random_device entropy;
        s->m_InstanceId = (static_cast<u64>(entropy()) << 32) ^ entropy();
    }
    s->m_Desc = desc;
    s->m_Dxc = desc.m_Dxc.empty() ? FindDxc() : desc.m_Dxc;
    std::error_code ec;
    if (!s->m_Dxc.empty())
    {
        s->m_DxcIdentity =
            std::to_string(fs::file_size(s->m_Dxc, ec)) + ":" +
            std::to_string(static_cast<long long>(fs::last_write_time(s->m_Dxc, ec).time_since_epoch().count()));
    }
    if (!desc.m_CacheDir.empty())
    {
        fs::create_directories(desc.m_CacheDir, ec);
        s->m_WorkDir = fs::path(desc.m_CacheDir) / "tmp";
    }
    else
    {
        s->m_WorkDir = fs::temp_directory_path(ec) / "prismlab_shaders";
    }
    fs::create_directories(s->m_WorkDir, ec);
    const u32 workers = std::max(1u, desc.m_Workers);
    for (u32 i = 0; i < workers; ++i)
    {
        s->m_Threads.emplace_back
        (
            [s]
            {
                WorkerLoop(*s);
            }
        );
    }
    return s;
}

void ShaderServiceDestroy(ShaderService* service)
{
    if (!service)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(service->m_Mutex);
        service->m_Stop = true;
        for (auto& [key, slot] : service->m_Slots)
        {
            if (slot.m_Cancel)
            {
                slot.m_Cancel->store(true);  // running DXC processes end at the next poll
            }
        }
    }
    service->m_Wake.notify_all();
    for (std::thread& t : service->m_Threads)
    {
        t.join();
    }
    delete service;
}

const std::string& DxcPath(const ShaderService& service)
{
    return service.m_Dxc;
}

u64 ShaderHash(const ShaderService& s, const ShaderRequest& r)
{
    u64 h = core::Fnv1a64(s.m_DxcIdentity);
    const u8 target = static_cast<u8>(r.m_Target);
    h = core::Fnv1a64(&target, 1, h);
    h = core::Fnv1a64(r.m_Profile, h);
    h = core::Fnv1a64(r.m_Entry, h);
    return core::Fnv1a64(r.m_Hlsl, h);
}

void Submit(ShaderService& s, const ShaderRequest& request)
{
    const u64 hash = ShaderHash(s, request);
    std::string diskBlob;
    const fs::path diskPath = s.m_Desc.m_CacheDir.empty()
                                  ? fs::path()
                                  : fs::path(s.m_Desc.m_CacheDir) / (Hex(hash) + Extension(request.m_Target));
    {
        std::lock_guard<std::mutex> lock(s.m_Mutex);
        const bool inMemory = s.m_Memory.count(hash) != 0;
        if (!inMemory && !diskPath.empty() && ReadFileContents(diskPath, diskBlob))
        {
            s.m_Memory[hash].assign(diskBlob.begin(), diskBlob.end());
        }
    }
    std::lock_guard<std::mutex> lock(s.m_Mutex);
    Slot& slot = s.m_Slots[{ request.m_Key, static_cast<u8>(request.m_Target) }];
    if (slot.m_Cancel)
    {
        slot.m_Cancel->store(true);  // supersede the previous request
    }
    slot.m_Ticket = s.m_NextTicket++;
    slot.m_Cancel = std::make_shared<std::atomic<bool>>(false);
    auto cached = s.m_Memory.find(hash);
    if (cached != s.m_Memory.end())
    {
        ++s.m_Stats.m_CacheHits;
        slot.m_Result.m_State = ShaderState::READY;
        slot.m_Result.m_Blob = cached->second;
        slot.m_Result.m_Hash = hash;
        slot.m_Result.m_Error.clear();
        slot.m_Result.m_FromCache = true;
        return;
    }
    slot.m_Result.m_State = ShaderState::COMPILING;
    Job job;
    job.m_Ticket = slot.m_Ticket;
    job.m_Request = request;
    job.m_Hash = hash;
    job.m_Cancel = slot.m_Cancel;
    s.m_Queue.push_back(std::move(job));
    s.m_Wake.notify_one();
}

bool Query(const ShaderService& s, u64 key, ShaderTarget target, ShaderResult* out)
{
    std::lock_guard<std::mutex> lock(s.m_Mutex);
    auto found = s.m_Slots.find({ key, static_cast<u8>(target) });
    if (found == s.m_Slots.end())
    {
        *out = ShaderResult{};
        return false;
    }
    *out = found->second.m_Result;
    return true;
}

void WaitIdle(ShaderService& s)
{
    std::unique_lock<std::mutex> lock(s.m_Mutex);
    s.m_Idle.wait
    (
        lock,
        [&]
        {
            return s.m_Queue.empty() && s.m_Running == 0;
        }
    );
}

ShaderServiceStats Stats(const ShaderService& s)
{
    std::lock_guard<std::mutex> lock(s.m_Mutex);
    return s.m_Stats;
}
}  // namespace material
