// source/scene/SceneJson.cpp
// Scene JSON through engine/reflect. Paradigm: DOD (free functions).
#include "SceneJson.h"

#include <cstdio>
#include <utility>
#include <vector>

#include <platform/FileWrite.h>

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Json.h>

REFLECT_DECLARE_MODULE(prismlab_scene);
#endif

namespace scene
{
namespace
{
const char* const NOT_BUILT_IN = "reflection is not built in";

// `error` may be null: callers that only want the yes or no pass nothing.
void SetError(std::string* error, const std::string& text)
{
    if (error != nullptr)
    {
        *error = text;
    }
}

// False on a missing file and on a read error (fread returns 0 for both the end and an error: ferror tells them apart).
bool ReadWholeFile(const char* path, std::string& text)
{
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
    {
        return false;
    }
    char buffer[4096];
    size_t count = 0;
    text.clear();
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, count);
    }
    const bool isReadError = std::ferror(file) != 0;
    std::fclose(file);
    return !isReadError;
}
}  // namespace

#if defined(PRISMLAB_HAS_REFLECT)
void RegisterSceneReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(prismlab_scene)(registry);
}

const reflect::TypeInfo* SceneTablesType(const reflect::Registry& registry)
{
    return reflect::FindType(registry, "scene::SceneTables");
}

const reflect::TypeInfo* NodeRecordType(const reflect::Registry& registry)
{
    return reflect::FindType(registry, "scene::NodeRecord");
}

std::string SceneToJson(SceneTables& scene, const reflect::Registry& registry, bool isPretty)
{
    const reflect::TypeInfo* type = SceneTablesType(registry);
    if (type == nullptr)
    {
        return {};
    }
    FlushStructure(scene);
    std::string text;
    reflect::WriteJson(text, &scene, *type, { .m_UsePrettyPrint = isPretty });
    return text;
}

SceneCheck SceneFromJson(SceneTables& scene, std::string_view text, const reflect::Registry& registry)
{
    const reflect::TypeInfo* type = SceneTablesType(registry);
    if (type == nullptr)
    {
        return { .m_IsValid = false, .m_Message = "scene::SceneTables is not registered" };
    }
    SceneTables incoming;  // parsed aside, so a bad file leaves the scene as it was
    const reflect::JsonResult parsed = reflect::ReadJson(text, &incoming, *type);
    if (!parsed.m_IsOk)
    {
        return { .m_IsValid = false, .m_Message = parsed.m_Message + " at offset " + std::to_string(parsed.m_Offset) };
    }
    const SceneCheck saved = CheckSavedColumns(incoming);
    if (!saved.m_IsValid)
    {
        return saved;
    }
    // Build the runtime of the incoming scene aside first: if that fails, `scene` has not been touched. Only then is the
    // old content cleared (which keeps its handle generations, so old handles go stale) and the new columns moved in.
    const SceneCheck prepared = RebuildRuntime(incoming);
    if (!prepared.m_IsValid)
    {
        return prepared;
    }
    ClearScene(scene);  // frees the old handles and keeps their generations
    scene.m_FileVersion = incoming.m_FileVersion;
    scene.m_Names = std::move(incoming.m_Names);
    scene.m_Parents = std::move(incoming.m_Parents);
    scene.m_Locals = std::move(incoming.m_Locals);
    scene.m_IsVisible = std::move(incoming.m_IsVisible);
    scene.m_ModelInstances = std::move(incoming.m_ModelInstances);
    scene.m_SourceNodes = std::move(incoming.m_SourceNodes);
    return RebuildRuntime(scene);
}
#else
void RegisterSceneReflection(reflect::Registry&)
{
}

const reflect::TypeInfo* SceneTablesType(const reflect::Registry&)
{
    return nullptr;
}

const reflect::TypeInfo* NodeRecordType(const reflect::Registry&)
{
    return nullptr;
}

std::string SceneToJson(SceneTables&, const reflect::Registry&, bool)
{
    return {};
}

SceneCheck SceneFromJson(SceneTables&, std::string_view, const reflect::Registry&)
{
    return { .m_IsValid = false, .m_Message = NOT_BUILT_IN };
}
#endif

bool SaveSceneFile(SceneTables& scene, const reflect::Registry& registry, const char* path, std::string* error)
{
    std::string text = SceneToJson(scene, registry, true);
    if (text.empty())
    {
        SetError(error, NOT_BUILT_IN);
        return false;
    }
    text += '\n';
    const std::vector<u8> bytes(text.begin(), text.end());
    const platform::PlatformStatus status = platform::WriteFileAtomically(path, bytes);
    if (status != platform::PlatformStatus::OK)
    {
        SetError(error, std::string("cannot write ") + path + " (" + platform::GetPlatformStatusName(status) + ")");
        return false;
    }
    return true;
}

bool LoadSceneFile(SceneTables& scene, const reflect::Registry& registry, const char* path, std::string* error)
{
    std::string text;
    if (!ReadWholeFile(path, text))
    {
        SetError(error, std::string("cannot read ") + path);
        return false;
    }
    const SceneCheck result = SceneFromJson(scene, text, registry);
    if (!result.m_IsValid)
    {
        SetError(error, result.m_Message);
    }
    return result.m_IsValid;
}
}  // namespace scene
