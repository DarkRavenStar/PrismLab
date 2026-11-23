// Source/Render/ShaderBlobs.cpp
// See ShaderBlobs.h.
#include "ShaderBlobs.h"

#include <cstdio>

#include "SDL3/SDL.h"

namespace render
{
namespace
{
constexpr size_t MAX_BLOB_PATH_LENGTH = 512;  // longest "<directory>/<file name>" read; a longer path counts as not found
}  // namespace

bool ReadShaderBlob(const char* directory, const char* fileName, std::vector<u8>& out)
{
    char path[MAX_BLOB_PATH_LENGTH];
    const int length = std::snprintf(path, sizeof path, "%s/%s", directory, fileName);
    if (length < 0 || static_cast<size_t>(length) >= sizeof path)
    {
        return false;
    }
    size_t size = 0;
    void* data = SDL_LoadFile(path, &size);
    if (data == nullptr)
    {
        return false;
    }
    out.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
    SDL_free(data);
    return true;
}

bool ReadShaderBlobPair(const char* directory, const char* shader, const char* entry, std::vector<u8>& spirv, std::vector<u8>& dxil)
{
    char name[MAX_BLOB_PATH_LENGTH];
    std::snprintf(name, sizeof name, "%s.%s.spv", shader, entry);
    if (!ReadShaderBlob(directory, name, spirv))
    {
        return false;
    }
    std::snprintf(name, sizeof name, "%s.%s.dxil", shader, entry);
    return ReadShaderBlob(directory, name, dxil);
}
}  // namespace render
