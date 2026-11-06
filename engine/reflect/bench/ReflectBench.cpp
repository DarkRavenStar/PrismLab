// engine/reflect/bench/ReflectBench.cpp
// Runtime side of the table-versus-template comparison (tools/metagen/RUNTIME_VARIANTS.md). Built once per variant from
// the same fixture (Fixture200.h); prints one line per measurement, `name value unit`.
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

#include <reflect/Json.h>
#include <reflect/Registry.h>

#include "BenchWorld.h"

REFLECT_DECLARE_MODULE(REFLECT_BENCH_MODULE);

namespace
{
constexpr int OBJECT_COUNT = 10000;
constexpr int LOOKUP_COUNT = 1000000;
constexpr int REPEAT_COUNT = 5; // best of

double NowSeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <typename Body>
double MeasureBestSeconds(Body&& body)
{
    double best = 1e9;
    for (int i = 0; i < REPEAT_COUNT; ++i)
    {
        const double startSeconds = NowSeconds();
        body();
        best = std::min(best, NowSeconds() - startSeconds);
    }
    return best;
}

volatile f64 g_Sink = 0; // keeps the optimiser from dropping the measured loops

f64 ReadNumericValue(const char* address, const reflect::TypeInfo& type)
{
    switch (type.m_Kind)
    {
        case reflect::TypeKind::F32:
            return *reinterpret_cast<const f32*>(address);
        case reflect::TypeKind::I32:
            return *reinterpret_cast<const i32*>(address);
        case reflect::TypeKind::U32:
            return *reinterpret_cast<const u32*>(address);
        case reflect::TypeKind::BOOL:
            return *reinterpret_cast<const bool*>(address) ? 1.0 : 0.0;
        default:
            return 0.0;
    }
}
} // namespace

int main()
{
    reflect::Registry registry = reflect::MakeRegistry();
    std::string errors;
    const double registerSeconds = MeasureBestSeconds
    (
        [&]
        {
            registry = reflect::MakeRegistry();
            REFLECT_MODULE_FUNCTION(REFLECT_BENCH_MODULE)(registry);
            if (!reflect::FinalizeRegistry(registry, &errors))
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
    world.m_Items.resize(OBJECT_COUNT);
    for (int i = 0; i < OBJECT_COUNT; ++i)
    {
        fixture::F7& item = world.m_Items[static_cast<size_t>(i)];
        item.m_A = static_cast<f32>(i) * 0.5f;
        item.m_C = -i;
        item.m_D = static_cast<u32>(i) * 3u;
        item.m_E = (i & 1) != 0;
        item.m_F = "item " + std::to_string(i);
        item.m_G = { 1.0f, 2.0f, static_cast<f32>(i) };
        item.m_H = static_cast<fixture::Color>(i % 3);
        item.m_I[i % 4] = 1.25f;
        item.m_J = { i, i + 1 };
    }

    const double iterateSeconds = MeasureBestSeconds
    (
        [&]
        {
            f64 sum = 0;
            for (const fixture::F7& item : world.m_Items)
            {
                const char* itemAddress = reinterpret_cast<const char*>(&item);
                for (const reflect::FieldInfo& field : reflect::Fields(*itemType))
                {
                    if (field.m_Container == reflect::ContainerKind::NONE)
                    {
                        sum += ReadNumericValue(itemAddress + field.m_Offset, *field.m_Type);
                    }
                }
            }
            g_Sink = sum;
        }
    );

    const char* const names[] = { "m_A", "m_B", "m_C", "m_D", "m_E", "m_F", "m_G", "m_H", "m_I", "m_J" };
    const double lookupSeconds = MeasureBestSeconds
    (
        [&]
        {
            u64 hits = 0;
            for (int i = 0; i < LOOKUP_COUNT; ++i)
            {
                hits += reflect::FindField(*itemType, names[i % 10]) != nullptr;
            }
            g_Sink = static_cast<f64>(hits);
        }
    );

    std::string text;
    reflect::JsonOptions fastOptions;
    reflect::JsonOptions genericOptions;
    genericOptions.m_UseFastPaths = false;
    const double writeSeconds = MeasureBestSeconds
    (
        [&]
        {
            reflect::WriteJson(text, &world, *worldType, fastOptions);
        }
    );
    const size_t jsonSize = text.size();
    bench::World readBack;
    bool isReadOk = true;
    const double readSeconds = MeasureBestSeconds
    (
        [&]
        {
            readBack.m_Items.clear();
            isReadOk &= reflect::ReadJson(text, &readBack, *worldType, fastOptions).m_IsOk;
        }
    );
    std::string genericText;
    const double writeGenericSeconds = MeasureBestSeconds
    (
        [&]
        {
            reflect::WriteJson(genericText, &world, *worldType, genericOptions);
        }
    );
    const double readGenericSeconds = MeasureBestSeconds
    (
        [&]
        {
            readBack.m_Items.clear();
            isReadOk &= reflect::ReadJson(genericText, &readBack, *worldType, genericOptions).m_IsOk;
        }
    );
    const bool isRoundTripEqual = text == genericText && readBack.m_Items.size() == world.m_Items.size() &&
                                  readBack.m_Items[9999].m_F == "item 9999";

    std::printf("variant %s\n", REFLECT_BENCH_VARIANT);
    std::printf("types %zu\n", registry.m_Types.size());
    std::printf("register %.3f ms\n", registerSeconds * 1000.0);
    std::printf("iterate %.3f ms\n", iterateSeconds * 1000.0);
    std::printf("lookup %.2f ns\n", lookupSeconds * 1e9 / LOOKUP_COUNT);
    std::printf("write %.3f ms\n", writeSeconds * 1000.0);
    std::printf("read %.3f ms\n", readSeconds * 1000.0);
    std::printf("write_generic %.3f ms\n", writeGenericSeconds * 1000.0);
    std::printf("read_generic %.3f ms\n", readGenericSeconds * 1000.0);
    std::printf("json_bytes %zu\n", jsonSize);
    std::printf("roundtrip %s\n", isReadOk && isRoundTripEqual ? "ok" : "FAILED");
    return isReadOk && isRoundTripEqual ? 0 : 1;
}
