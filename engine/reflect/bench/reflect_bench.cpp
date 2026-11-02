// engine/reflect/bench/reflect_bench.cpp
// Runtime side of the table-versus-template comparison (tools/metagen/COMPARISON.md). Built once per variant from
// the same fixture (fixture_200.h); prints one line per measurement, `name value unit`.
//   register   MetaRegister + Finalize of the 200-struct fixture
//   iterate    sum of every numeric field of 10k objects through FieldInfo tables
//   lookup     FindField by name, 1M lookups over the 10 field names
//   write      WriteJson of 10k objects (one vector), fast paths on (template variant has them)
//   read       ReadJson of the same text
//   write/read generic: the same with JsonOptions::m_UseFastPaths = false (the table walk in both variants)
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include <reflect/json.h>
#include <reflect/reflect.h>

#include "bench_world.h"

REFLECT_DECLARE_MODULE(REFLECT_BENCH_MODULE);

namespace
{
constexpr int OBJECTS = 10000;
constexpr int LOOKUPS = 1000000;
constexpr int REPEATS = 5; // best of

double Now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <typename F>
double Best(F&& body)
{
    double best = 1e9;
    for (int i = 0; i < REPEATS; ++i)
    {
        const double t0 = Now();
        body();
        best = std::min(best, Now() - t0);
    }
    return best;
}

volatile f64 g_Sink = 0; // keeps the optimiser from dropping the measured loops

f64 NumericValue(const char* p, const reflect::TypeInfo& t)
{
    switch (t.m_Kind)
    {
        case reflect::TypeKind::F32:
            return *reinterpret_cast<const f32*>(p);
        case reflect::TypeKind::I32:
            return *reinterpret_cast<const i32*>(p);
        case reflect::TypeKind::U32:
            return *reinterpret_cast<const u32*>(p);
        case reflect::TypeKind::BOOL:
            return *reinterpret_cast<const bool*>(p) ? 1.0 : 0.0;
        default:
            return 0.0;
    }
}
} // namespace

int main()
{
    reflect::Registry registry = reflect::MakeRegistry();
    std::string errors;
    const double registerSeconds = Best
    (
        [&]
        {
            registry = reflect::MakeRegistry();
            REFLECT_MODULE_FUNCTION(REFLECT_BENCH_MODULE)(registry);
            if (!reflect::Finalize(registry, &errors))
            {
                std::printf("Finalize failed:\n%s", errors.c_str());
            }
        }
    );
    const reflect::TypeInfo* itemType = reflect::TypeOf<fixture::F7>(registry);
    const reflect::TypeInfo* worldType = reflect::TypeOf<bench::World>(registry);
    if (!itemType || !worldType)
    {
        std::printf("types missing\n");
        return 1;
    }

    bench::World world;
    world.m_Items.resize(OBJECTS);
    for (int i = 0; i < OBJECTS; ++i)
    {
        fixture::F7& o = world.m_Items[static_cast<size_t>(i)];
        o.m_A = static_cast<f32>(i) * 0.5f;
        o.m_C = -i;
        o.m_D = static_cast<u32>(i) * 3u;
        o.m_E = (i & 1) != 0;
        o.m_F = "item " + std::to_string(i);
        o.m_G = { 1.0f, 2.0f, static_cast<f32>(i) };
        o.m_H = static_cast<fixture::Color>(i % 3);
        o.m_I[i % 4] = 1.25f;
        o.m_J = { i, i + 1 };
    }

    const double iterateSeconds = Best
    (
        [&]
        {
            f64 sum = 0;
            for (const fixture::F7& o : world.m_Items)
            {
                const char* base = reinterpret_cast<const char*>(&o);
                for (const reflect::FieldInfo& f : reflect::Fields(*itemType))
                {
                    if (f.m_Container == reflect::Container::NONE)
                    {
                        sum += NumericValue(base + f.m_Offset, *f.m_Type);
                    }
                }
            }
            g_Sink = sum;
        }
    );

    const char* const names[] = { "m_A", "m_B", "m_C", "m_D", "m_E", "m_F", "m_G", "m_H", "m_I", "m_J" };
    const double lookupSeconds = Best
    (
        [&]
        {
            u64 hits = 0;
            for (int i = 0; i < LOOKUPS; ++i)
            {
                hits += reflect::FindField(*itemType, names[i % 10]) != nullptr;
            }
            g_Sink = static_cast<f64>(hits);
        }
    );

    std::string text;
    reflect::JsonOptions fast;
    reflect::JsonOptions generic;
    generic.m_UseFastPaths = false;
    const double writeSeconds = Best
    (
        [&]
        {
            reflect::WriteJson(text, &world, *worldType, fast);
        }
    );
    const size_t bytes = text.size();
    bench::World back;
    bool readOk = true;
    const double readSeconds = Best
    (
        [&]
        {
            back.m_Items.clear();
            readOk &= reflect::ReadJson(text, &back, *worldType, fast).m_Ok;
        }
    );
    std::string genericText;
    const double writeGenericSeconds = Best
    (
        [&]
        {
            reflect::WriteJson(genericText, &world, *worldType, generic);
        }
    );
    const double readGenericSeconds = Best
    (
        [&]
        {
            back.m_Items.clear();
            readOk &= reflect::ReadJson(genericText, &back, *worldType, generic).m_Ok;
        }
    );
    const bool same =
        text == genericText && back.m_Items.size() == world.m_Items.size() && back.m_Items[9999].m_F == "item 9999";

    std::printf("variant %s\n", REFLECT_BENCH_VARIANT);
    std::printf("types %zu\n", registry.m_Types.size());
    std::printf("register %.3f ms\n", registerSeconds * 1000.0);
    std::printf("iterate %.3f ms\n", iterateSeconds * 1000.0);
    std::printf("lookup %.2f ns\n", lookupSeconds * 1e9 / LOOKUPS);
    std::printf("write %.3f ms\n", writeSeconds * 1000.0);
    std::printf("read %.3f ms\n", readSeconds * 1000.0);
    std::printf("write_generic %.3f ms\n", writeGenericSeconds * 1000.0);
    std::printf("read_generic %.3f ms\n", readGenericSeconds * 1000.0);
    std::printf("json_bytes %zu\n", bytes);
    std::printf("roundtrip %s\n", readOk && same ? "ok" : "FAILED");
    return readOk && same ? 0 : 1;
}
