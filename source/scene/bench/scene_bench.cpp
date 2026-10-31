// source/scene/bench/scene_bench.cpp
// scene_bench: transform propagation and extraction per frame at 10k / 100k objects, three depth profiles, 0/1/8 workers.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <jobs/jobs.h>
#include <render/mesh.h>
#include <scene/scene.h>
#include <scene/systems.h>

using namespace scene;

namespace
{
constexpr u32 OBJECT_COUNTS[] = { 10000, 100000 };
constexpr u32 DEPTH_PROFILES[] = { 1, 5, 12 };  // levels: flat roots, 5 levels, 12 levels
constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
constexpr u32 WARMUP_FRAMES = 3;
constexpr u32 DEFAULT_FRAMES = 30;
constexpr f32 FRAME_SECONDS = 1.0f / 60.0f;
constexpr f32 ROOT_SPACING = 0.5f;
constexpr f32 STEP_PER_FRAME = 0.01f;

f64 NowMs()
{
    return std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

f64 Median(std::vector<f64>& values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

f64 SystemMs(Scene& scene, const char* name)
{
    const entities::SystemInfo* system = entities::GetSchedule(scene.m_World).Find(name);
    return system != nullptr ? system->m_LastMs : 0.0;
}

// Sum of the propagation systems' last run times (Compose L*, Gather L*).
f64 PropagationMs(Scene& scene)
{
    f64 total = 0.0;
    for (const auto& system : entities::GetSchedule(scene.m_World).Systems())
    {
        if (system->m_Name.rfind(SYSTEM_COMPOSE_PREFIX, 0) == 0 || system->m_Name.rfind(SYSTEM_GATHER_PREFIX, 0) == 0)
        {
            total += system->m_LastMs;
        }
    }
    return total;
}

struct Result
{
    f64 m_MovedFrameMs = 0.0;  // every root moved: the whole scene recomposes and every row is re-extracted
    f64 m_MovedPropagateMs = 0.0;
    f64 m_MovedExtractMs = 0.0;
    f64 m_IdleFrameMs = 0.0;  // nothing moved: dirty skipping only
    f64 m_BuildMs = 0.0;  // create + first Update (all rows added)
};

// `levels` chains: level L holds count / levels objects, object i of level L is the child of object i of level L-1.
Result Run(u32 count, u32 levels, u32 workers, u32 frames)
{
    jobs::JobSystem jobs(workers);
    render::MeshTable meshes = render::CreateMeshTable();
    render::MaterialTable materials = render::CreateMaterialTable();
    const render::MeshHandle mesh = render::AddMesh(meshes, render::MakeMesh(render::MeshShape::CUBE));
    const render::MaterialHandle material = render::AddMaterial(materials, {});
    render::InstanceTable instances;
    Result result;
    {
        Scene scene(jobs);
        AttachRenderTables(scene, &instances, &meshes);
        const f64 buildStart = NowMs();
        const u32 perLevel = count / levels;
        std::vector<entities::EntityHandle> previous(perLevel, entities::INVALID_ENTITY);
        std::vector<entities::EntityHandle> roots;
        for (u32 level = 0; level < levels; ++level)
        {
            for (u32 i = 0; i < perLevel; ++i)
            {
                ObjectDesc desc;
                desc.m_Parent = previous[i];
                desc.m_Local.m_Position = { level == 0 ? static_cast<f32>(i) * ROOT_SPACING : 0.0f, 1.0f, 0.0f };
                desc.m_Mesh = mesh;
                desc.m_Material = material;
                previous[i] = CreateObject(scene, desc);
                if (level == 0)
                {
                    roots.push_back(previous[i]);
                }
            }
        }
        Update(scene, FRAME_SECONDS);
        result.m_BuildMs = NowMs() - buildStart;

        std::vector<f64> moved;
        std::vector<f64> propagate;
        std::vector<f64> extract;
        std::vector<f64> idle;
        for (u32 frame = 0; frame < WARMUP_FRAMES + frames; ++frame)
        {
            for (u32 i = 0; i < roots.size(); ++i)
            {
                Transform t;
                t.m_Position = { static_cast<f32>(i) * ROOT_SPACING, static_cast<f32>(frame) * STEP_PER_FRAME, 0.0f };
                SetLocalTransform(scene, roots[i], t);
            }
            const f64 t0 = NowMs();
            Update(scene, FRAME_SECONDS);
            const f64 t1 = NowMs();
            Update(scene, FRAME_SECONDS);  // nothing changed since the last frame
            const f64 t2 = NowMs();
            if (frame >= WARMUP_FRAMES)
            {
                moved.push_back(t1 - t0);
                idle.push_back(t2 - t1);
            }
            // The systems' own timings belong to the idle frame now; re-run a moved frame for them.
            for (u32 i = 0; i < roots.size(); ++i)
            {
                Transform t;
                t.m_Position = { static_cast<f32>(i) * ROOT_SPACING, static_cast<f32>(frame) * STEP_PER_FRAME, 1.0f };
                SetLocalTransform(scene, roots[i], t);
            }
            Update(scene, FRAME_SECONDS);
            if (frame >= WARMUP_FRAMES)
            {
                propagate.push_back(PropagationMs(scene));
                extract.push_back(SystemMs(scene, SYSTEM_EXTRACT));
            }
        }
        result.m_MovedFrameMs = Median(moved);
        result.m_MovedPropagateMs = Median(propagate);
        result.m_MovedExtractMs = Median(extract);
        result.m_IdleFrameMs = Median(idle);
    }
    render::DestroyMaterialTable(materials);
    render::DestroyMeshTable(meshes);
    return result;
}
}  // namespace

int main(int argc, char** argv)
{
    u32 frames = DEFAULT_FRAMES;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::strcmp(argv[i], "--frames") == 0)
        {
            frames = static_cast<u32>(std::max(1, std::atoi(argv[i + 1])));
        }
    }
    std::printf
    (
        "scene_bench: median of %u frames (ms). moved = every root moved (all objects recompose and re-extract)\n",
        frames
    );
    std::printf
    (
        "%8s %6s %7s | %9s %9s %9s | %9s | %9s\n",
        "objects",
        "levels",
        "workers",
        "moved",
        "propagate",
        "extract",
        "idle",
        "build"
    );
    for (const u32 count : OBJECT_COUNTS)
    {
        for (const u32 levels : DEPTH_PROFILES)
        {
            for (const u32 workers : WORKER_COUNTS)
            {
                const Result r = Run(count, levels, workers, frames);
                std::printf
                (
                    "%8u %6u %7u | %9.3f %9.3f %9.3f | %9.3f | %9.1f\n",
                    count,
                    levels,
                    workers,
                    r.m_MovedFrameMs,
                    r.m_MovedPropagateMs,
                    r.m_MovedExtractMs,
                    r.m_IdleFrameMs,
                    r.m_BuildMs
                );
                std::fflush(stdout);
            }
        }
    }
    return 0;
}
