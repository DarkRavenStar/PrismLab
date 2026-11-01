// source/scene/bench/scene_bench.cpp
// scene_bench: transform propagation and extraction per frame at 10k / 100k objects, three depth profiles, 0/1/8 workers,
// each against a plain-array DOD reference (the DOD-vs-entity store phase table: gather, compose, extract per scenario).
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
// Rows per chunk of the reference loops: the entity store default (entities::CHUNK_ROWS), so both split the work alike.
constexpr u32 REFERENCE_CHUNK_ROWS = entities::CHUNK_ROWS;

// Which fixes are on (--lookup query|cached, --changed-only 0|1): the BEFORE table is `--lookup query --changed-only 0`.
ParentLookupMode g_LookupMode = ParentLookupMode::CACHED_COLUMNS;
bool g_ChangedOnly = true;
bool g_ShuffleCreation = false;  // --shuffle: each level is created in a scrambled order, so parent rows are scattered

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

// Times of one frame split like the schedule: Gather L*, Compose L*, extraction.
struct PhaseTimes
{
    f64 m_GatherMs = 0.0;
    f64 m_ComposeMs = 0.0;
    f64 m_ExtractMs = 0.0;
    f64 m_TotalMs = 0.0;
};

// Scenarios: nothing moved; one root moved (its chain of `levels` objects recomposes); every root moved.
enum Scenario : u32
{
    SCENARIO_IDLE,
    SCENARIO_ONE_ROOT,
    SCENARIO_MOVED,
    SCENARIO_COUNT,
};
constexpr const char* SCENARIO_NAMES[SCENARIO_COUNT] = { "idle", "one root", "moved" };

struct Result
{
    PhaseTimes m_Entity[SCENARIO_COUNT];
    PhaseTimes m_Dod[SCENARIO_COUNT];
    f64 m_BuildMs = 0.0;  // create + first Update (all rows added)
};

// ------------------------------------------------------------------------------------------------ DOD reference
// The same propagation as plain arrays. Objects are stored level by level (level L is one contiguous range, object i of
// level L is the child of object i of level L-1), so a parent read is a sequential read. It mirrors the entity store systems pass
// for pass (gather copies the parent matrix into ParentWorld, compose multiplies, extraction calls
// render::SetTransform for changed rows) so each phase compares like with like; the dirty-flag semantics are identical.
// A fused gather + compose would be faster still; the split is kept for the comparison.
struct DodScene
{
    u32 m_PerLevel = 0;
    u32 m_Levels = 0;
    std::vector<Transform> m_Local;
    std::vector<render::Affine> m_World;
    std::vector<render::Affine> m_ParentWorld;
    std::vector<u8> m_LocalDirty;
    std::vector<u8> m_WorldChanged;
    std::vector<u8> m_ParentChanged;
    std::vector<u32> m_Row;
};

void DodSetLocal(DodScene& dod, u32 object, const Transform& local)
{
    dod.m_Local[object] = local;
    dod.m_LocalDirty[object] = 1;
}

void DodGatherLevel(DodScene& dod, u32 level, jobs::JobSystem& jobs)
{
    const u32 begin = level * dod.m_PerLevel;
    auto body = [&](u32 from, u32 to, u32)
    {
        for (u32 i = from; i < to; ++i)
        {
            const u32 object = begin + i;
            const u32 parent = object - dod.m_PerLevel;
            const u8 changed = dod.m_WorldChanged[parent];
            dod.m_ParentChanged[object] = changed;
            if (changed != 0 || dod.m_LocalDirty[object] != 0)
            {
                dod.m_ParentWorld[object] = dod.m_World[parent];
            }
        }
    };
    jobs.ParallelFor("dod gather", dod.m_PerLevel, REFERENCE_CHUNK_ROWS, body);
}

void DodComposeLevel(DodScene& dod, u32 level, jobs::JobSystem& jobs)
{
    const u32 begin = level * dod.m_PerLevel;
    auto body = [&](u32 from, u32 to, u32)
    {
        for (u32 i = from; i < to; ++i)
        {
            const u32 object = begin + i;
            const bool skip = level == 0 ? dod.m_LocalDirty[object] == 0
                                         : (dod.m_LocalDirty[object] == 0 && dod.m_ParentChanged[object] == 0);
            if (skip)
            {
                dod.m_WorldChanged[object] = 0;
                continue;
            }
            const render::Affine local = LocalMatrix(dod.m_Local[object]);
            dod.m_World[object] = level == 0 ? local : MultiplyAffine(dod.m_ParentWorld[object], local);
            dod.m_LocalDirty[object] = 0;
            dod.m_WorldChanged[object] = 1;
        }
    };
    jobs.ParallelFor("dod compose", dod.m_PerLevel, REFERENCE_CHUNK_ROWS, body);
}

PhaseTimes DodFrame(DodScene& dod, jobs::JobSystem& jobs, render::InstanceTable& table, const render::MeshTable& meshes)
{
    PhaseTimes times;
    const f64 start = NowMs();
    DodComposeLevel(dod, 0, jobs);
    times.m_ComposeMs += NowMs() - start;
    for (u32 level = 1; level < dod.m_Levels; ++level)
    {
        const f64 a = NowMs();
        DodGatherLevel(dod, level, jobs);
        const f64 b = NowMs();
        DodComposeLevel(dod, level, jobs);
        const f64 c = NowMs();
        times.m_GatherMs += b - a;
        times.m_ComposeMs += c - b;
    }
    const f64 extractStart = NowMs();
    for (u32 object = 0; object < dod.m_Local.size(); ++object)
    {
        if (dod.m_WorldChanged[object] != 0)
        {
            render::SetTransform(table, meshes, dod.m_Row[object], dod.m_World[object]);
        }
    }
    times.m_ExtractMs = NowMs() - extractStart;
    times.m_TotalMs = NowMs() - start;
    return times;
}

// ------------------------------------------------------------------------------------------------ entity store timings
// Sum of the last run times of the systems whose name starts with `prefix`.
f64 PrefixMs(Scene& scene, const char* prefix)
{
    f64 total = 0.0;
    for (const auto& system : entities::GetSchedule(scene.m_World).Systems())
    {
        if (system->m_Name.rfind(prefix, 0) == 0)
        {
            total += system->m_LastMs;
        }
    }
    return total;
}

PhaseTimes EntityPhases(Scene& scene, f64 totalMs)
{
    return { PrefixMs(scene, SYSTEM_GATHER_PREFIX),
             PrefixMs(scene, SYSTEM_COMPOSE_PREFIX),
             SystemMs(scene, SYSTEM_EXTRACT),
             totalMs };
}

PhaseTimes MedianPhases(const std::vector<PhaseTimes>& samples)
{
    auto pick = [&](f64 PhaseTimes::* member)
    {
        std::vector<f64> values;
        for (const PhaseTimes& sample : samples)
        {
            values.push_back(sample.*member);
        }
        return Median(values);
    };
    return { pick(&PhaseTimes::m_GatherMs),
             pick(&PhaseTimes::m_ComposeMs),
             pick(&PhaseTimes::m_ExtractMs),
             pick(&PhaseTimes::m_TotalMs) };
}

// `levels` chains: level L holds count / levels objects, object i of level L is the child of object i of level L-1.
Result Run(u32 count, u32 levels, u32 workers, u32 frames)
{
    jobs::JobSystem jobs(workers);
    render::MeshTable meshes = render::CreateMeshTable();
    render::MaterialTable materials = render::CreateMaterialTable();
    const render::MeshHandle mesh = render::AddMesh(meshes, render::MakeMesh(render::MeshShape::CUBE));
    const render::MaterialHandle material = render::AddMaterial(materials, {});
    render::InstanceTable instances;
    render::InstanceTable dodInstances;
    Result result;
    {
        Scene scene(jobs);
        AttachRenderTables(scene, &instances, &meshes);
        PropagationLevels& levelState = entities::GetResource<PropagationLevels>(scene.m_World);
        levelState.m_LookupMode = g_LookupMode;
        levelState.m_ChangedOnly = g_ChangedOnly;
        const f64 buildStart = NowMs();
        const u32 perLevel = count / levels;
        const u32 total = perLevel * levels;
        std::vector<entities::EntityHandle> previous(perLevel, entities::INVALID_ENTITY);
        std::vector<entities::EntityHandle> roots;
        DodScene dod;
        dod.m_PerLevel = perLevel;
        dod.m_Levels = levels;
        dod.m_Local.resize(total);
        dod.m_World.resize(total);
        dod.m_ParentWorld.resize(total);
        dod.m_LocalDirty.assign(total, 1);
        dod.m_WorldChanged.assign(total, 0);
        dod.m_ParentChanged.assign(total, 0);
        dod.m_Row.resize(total);
        std::vector<u32> order(perLevel);
        for (u32 level = 0; level < levels; ++level)
        {
            for (u32 i = 0; i < perLevel; ++i)
            {
                order[i] = i;
            }
            if (g_ShuffleCreation && level > 0)
            {
                u32 seed = 12345u + level;
                for (u32 i = perLevel; i > 1; --i)
                {
                    seed = seed * 1664525u + 1013904223u;  // LCG: a fixed scramble, same on every run
                    std::swap(order[i - 1], order[(seed >> 8) % i]);
                }
            }
            for (u32 k = 0; k < perLevel; ++k)
            {
                const u32 i = order[k];
                ObjectDesc desc;
                desc.m_Parent = previous[i];
                desc.m_Local.m_Position = { level == 0 ? static_cast<f32>(i) * ROOT_SPACING : 0.0f, 1.0f, 0.0f };
                desc.m_Mesh = mesh;
                desc.m_Material = material;
                previous[i] = CreateObject(scene, desc);
                dod.m_Local[level * perLevel + i] = desc.m_Local;
                if (level == 0)
                {
                    roots.push_back(previous[i]);
                }
            }
        }
        Update(scene, FRAME_SECONDS);
        result.m_BuildMs = NowMs() - buildStart;
        for (u32 object = 0; object < total; ++object)
        {
            dod.m_Row[object] = render::AddInstance
            (
                dodInstances,
                meshes,
                { .m_Mesh = mesh, .m_Material = material, .m_WorldFromLocal = {}, .m_PassMask = 1u }
            );
        }
        DodFrame(dod, jobs, dodInstances, meshes);  // settle the dirty flags like the first Update did

        std::vector<PhaseTimes> ecsSamples[SCENARIO_COUNT];
        std::vector<PhaseTimes> dodSamples[SCENARIO_COUNT];
        for (u32 frame = 0; frame < WARMUP_FRAMES + frames; ++frame)
        {
            for (u32 scenario = 0; scenario < SCENARIO_COUNT; ++scenario)
            {
                // One unmeasured frame first, so flags left by the previous scenario's frame are cleared (an idle
                // frame must follow an idle frame, as in a running editor).
                Update(scene, FRAME_SECONDS);
                DodFrame(dod, jobs, dodInstances, meshes);
                const u32 movedRoots = scenario == SCENARIO_IDLE ? 0 : (scenario == SCENARIO_ONE_ROOT ? 1 : perLevel);
                for (u32 i = 0; i < movedRoots; ++i)
                {
                    Transform t;
                    t.m_Position = { static_cast<f32>(i) * ROOT_SPACING,
                                     static_cast<f32>(frame) * STEP_PER_FRAME,
                                     static_cast<f32>(scenario) };
                    SetLocalTransform(scene, roots[i], t);
                    DodSetLocal(dod, i, t);
                }
                const f64 t0 = NowMs();
                Update(scene, FRAME_SECONDS);
                const f64 ecsMs = NowMs() - t0;
                const PhaseTimes ecsTimes = EntityPhases(scene, ecsMs);
                const PhaseTimes dodTimes = DodFrame(dod, jobs, dodInstances, meshes);
                if (frame >= WARMUP_FRAMES)
                {
                    ecsSamples[scenario].push_back(ecsTimes);
                    dodSamples[scenario].push_back(dodTimes);
                }
            }
        }
        for (u32 scenario = 0; scenario < SCENARIO_COUNT; ++scenario)
        {
            result.m_Entity[scenario] = MedianPhases(ecsSamples[scenario]);
            result.m_Dod[scenario] = MedianPhases(dodSamples[scenario]);
        }
    }
    render::DestroyMaterialTable(materials);
    render::DestroyMeshTable(meshes);
    return result;
}

// The DOD-vs-entity store table: per scenario, per phase, reference (D) and entity store (E) side by side, in ms.
void PrintPhaseTable(u32 count, u32 levels, u32 workers, const Result& r)
{
    std::printf
    (
        "\n%u objects, %u levels, %u workers (ms; D = plain arrays, E = scene systems)\n",
        count,
        levels,
        workers
    );
    std::printf
    (
        "%-9s | %8s %8s | %8s %8s | %8s %8s | %8s %8s\n",
        "scenario",
        "gather D",
        "gather E",
        "comp D",
        "comp E",
        "extr D",
        "extr E",
        "total D",
        "total E"
    );
    for (u32 s = 0; s < SCENARIO_COUNT; ++s)
    {
        const PhaseTimes& d = r.m_Dod[s];
        const PhaseTimes& e = r.m_Entity[s];
        std::printf
        (
            "%-9s | %8.3f %8.3f | %8.3f %8.3f | %8.3f %8.3f | %8.3f %8.3f\n",
            SCENARIO_NAMES[s],
            d.m_GatherMs,
            e.m_GatherMs,
            d.m_ComposeMs,
            e.m_ComposeMs,
            d.m_ExtractMs,
            e.m_ExtractMs,
            d.m_TotalMs,
            e.m_TotalMs
        );
    }
}
}  // namespace

int main(int argc, char** argv)
{
    u32 frames = DEFAULT_FRAMES;
    bool phasesOnly = false;  // --phases: only the 100k objects, 5 levels DOD-vs-entity store tables (0 and 8 workers)
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
        {
            frames = static_cast<u32>(std::max(1, std::atoi(argv[i + 1])));
        }
        if (std::strcmp(argv[i], "--lookup") == 0 && i + 1 < argc)
        {
            g_LookupMode =
                std::strcmp(argv[i + 1], "query") == 0 ? ParentLookupMode::QUERY_GET : ParentLookupMode::CACHED_COLUMNS;
        }
        if (std::strcmp(argv[i], "--changed-only") == 0 && i + 1 < argc)
        {
            g_ChangedOnly = std::atoi(argv[i + 1]) != 0;
        }
        if (std::strcmp(argv[i], "--shuffle") == 0)
        {
            g_ShuffleCreation = true;
        }
        if (std::strcmp(argv[i], "--phases") == 0)
        {
            phasesOnly = true;
        }
    }
    std::printf
    (
        "scene_bench: median of %u frames (ms). moved = every root moved (all objects recompose and re-extract)\n",
        frames
    );
    if (phasesOnly)
    {
        for (const u32 workers : { 0u, 8u })
        {
            PrintPhaseTable(100000, 5, workers, Run(100000, 5, workers, frames));
        }
        return 0;
    }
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
                const PhaseTimes& moved = r.m_Entity[SCENARIO_MOVED];
                std::printf
                (
                    "%8u %6u %7u | %9.3f %9.3f %9.3f | %9.3f | %9.1f\n",
                    count,
                    levels,
                    workers,
                    moved.m_TotalMs,
                    moved.m_GatherMs + moved.m_ComposeMs,
                    moved.m_ExtractMs,
                    r.m_Entity[SCENARIO_IDLE].m_TotalMs,
                    r.m_BuildMs
                );
                std::fflush(stdout);
                if (count == 100000 && levels == 5)
                {
                    PrintPhaseTable(count, levels, workers, r);
                }
            }
        }
    }
    return 0;
}
