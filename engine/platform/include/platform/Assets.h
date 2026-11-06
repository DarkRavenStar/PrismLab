// engine/platform/include/platform/Assets.h
// Read-only access to the data that ships with the application: one API over the three storage forms.
// Paradigm: DOD. An Asset is a plain record; Open/Read/Close are free functions; every call returns a PlatformStatus.
// Desktop: plain files under PlatformDesc::m_AssetRootDirectory. Android: AAssetManager_open (files inside the APK).
// HarmonyOS: OH_ResourceManager_OpenRawFile64 (resources/rawfile in the HAP). Paths are relative and use '/'.
// An Asset must be used from one thread at a time (reading moves a file position on every backend).
#pragma once

#include <span>
#include <vector>

#include <platform/PlatformConfig.h>

namespace platform
{
    struct PlatformContext;

    struct Asset
    {
        void* m_Native = nullptr;  // FILE*, AAsset* or RawFile64*; null = not open
        u64 m_SizeBytes = 0;
    };

    // True for a path an asset call accepts: not empty, relative, forward slashes only, no "." or ".." component, no
    // empty component, no control characters. Pure; the backends call it first.
    bool IsValidAssetPath(const char* path);

    // Joins root and path with one '/' into `output`; INVALID_ARGUMENT when the path is invalid or does not fit. Pure.
    PlatformStatus JoinAssetPath(const char* root, const char* path, char* output, u32 outputCapacity);

    // NOT_FOUND when the asset does not exist, UNAVAILABLE on a mobile build whose context has no native manager.
    PlatformStatus OpenAsset(const PlatformContext& context, const char* path, Asset& asset);

    // Reads up to output.size() bytes starting at byte `offset`; bytesRead tells how many arrived (fewer at the end).
    PlatformStatus ReadAsset(Asset& asset, u64 offset, std::span<u8> output, u64& bytesRead);

    void CloseAsset(Asset& asset);

    // Open, read all, close. For shaders and fonts. The vector is resized to the asset size.
    PlatformStatus ReadWholeAsset(const PlatformContext& context, const char* path, std::vector<u8>& bytes);
}  // namespace platform
