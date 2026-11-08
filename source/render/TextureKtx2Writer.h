// source/render/TextureKtx2Writer.h
// A KTX2 file writer for plain 2D textures without supercompression. Vendored libktx here is the reader side only (it has no
// writer1.c / writer2.c), so the container is serialised by this small function; the data format descriptor and the key/value
// block still come from libktx (vk2dfd, ktxHashList_Serialize), and the file is read back by libktx's reader
// (ktxTexture2_CreateFromMemory), which checks it. Compiled with the libktx target because it needs its private headers.
#pragma once

#include <vector>

#include <core/BasicTypes.h>

namespace render
{
    struct Ktx2Level
    {
        const u8* m_Data = nullptr;
        u64 m_Size = 0;
    };

    struct Ktx2KeyValue
    {
        const char* m_Key = nullptr;
        const u8* m_Value = nullptr;
        u32 m_ValueSize = 0;
    };

    // levels[0] is the base level; blockBytes is the size of one texel block (4 for R8G8B8A8, 8 or 16 for the block codecs).
    // false when libktx has no data format descriptor for the format.
    bool WriteKtx2(
        u32 vkFormat,
        u32 width,
        u32 height,
        const std::vector<Ktx2Level>& levels,
        u32 blockBytes,
        const std::vector<Ktx2KeyValue>& keyValues,
        std::vector<u8>& bytes
    );
}  // namespace render
