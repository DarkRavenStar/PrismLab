// Tools/common/FileIo.h
// The file helpers metagen and codeformat share: read a whole file or stream, write a file, write only when the bytes differ.
// Header-only, no engine dependency (the tools build without the engine). Paths are as the C runtime takes them.
#pragma once

#include <cstdio>
#include <string>
#include <string_view>

namespace toolscommon
{
// Size of one read when the stream has no size (a pipe). 
constexpr std::size_t READ_CHUNK_BYTES = 1 << 16;

// Reads a stream to its end; false on a read error (fread returns 0 at the end and on an error alike, ferror tells them apart).
inline bool ReadStream(std::FILE* file, std::string& out)
{
    out.clear();
    char buffer[READ_CHUNK_BYTES];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        out.append(buffer, got);
    }
    return !std::ferror(file);
}

inline bool ReadFileContents(const std::string& path, std::string& out)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return false;
    }
    const bool isRead = ReadStream(file, out);
    std::fclose(file);
    return isRead;
}

inline bool WriteFileContents(const std::string& path, std::string_view data)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr)
    {
        return false;
    }
    const bool isWritten = data.empty() || std::fwrite(data.data(), 1, data.size(), file) == data.size();
    return std::fclose(file) == 0 && isWritten;
}

// Writes only when the bytes differ, so the build system recompiles nothing spuriously. Returns 1 written (or stale in a
// check-only run), 0 unchanged, -1 error.
inline int WriteIfChanged(const std::string& path, std::string_view data, bool isCheckOnly)
{
    std::string old;
    if (ReadFileContents(path, old) && old == data)
    {
        return 0;
    }
    if (isCheckOnly)
    {
        return 1;
    }
    return WriteFileContents(path, data) ? 1 : -1;
}
}  // namespace toolscommon
