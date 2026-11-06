// source/scene/SceneJson.cpp
// Scene JSON through engine/reflect. Paradigm: DOD (free functions).
#include "SceneJson.h"

#include <fstream>
#include <sstream>
#include <utility>

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Json.h>

REFLECT_DECLARE_MODULE(prismlab_scene);
#endif

namespace scene
{
namespace
{
const char* const NOT_BUILT_IN = "reflection is not built in";
}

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
    const std::string text = SceneToJson(scene, registry, true);
    if (text.empty())
    {
        *error = NOT_BUILT_IN;
        return false;
    }
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text << '\n';
    if (!file)
    {
        *error = std::string("cannot write ") + path;
        return false;
    }
    return true;
}

bool LoadSceneFile(SceneTables& scene, const reflect::Registry& registry, const char* path, std::string* error)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        *error = std::string("cannot read ") + path;
        return false;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    const SceneCheck result = SceneFromJson(scene, buffer.str(), registry);
    if (!result.m_IsValid)
    {
        *error = result.m_Message;
    }
    return result.m_IsValid;
}
}  // namespace scene
