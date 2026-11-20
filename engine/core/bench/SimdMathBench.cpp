// engine/core/bench/SimdMathBench.cpp
// Micro-benchmark: the scalar reference (core::scalar) against the SIMD paths of Math.h, same inputs, same results.
// Run the Release build: engine_core_simd_math_bench [elements] [repeats]. Prints one line per function: nanoseconds per element
// (best of `repeats`) for both, and the speed-up. The backend actually used is named on the first line.
// Build it with the flags of the target you want to measure (-mavx2, -msse4.1, default SSE2, ARM64 NEON, or
// -DPRISMLAB_SIMD_FORCE_SCALAR=1 to see the fallback).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <core/Math.h>

using namespace core;

namespace
{
using Clock = std::chrono::steady_clock;

f32 g_Sink = 0.0f;  // keeps the optimizer from deleting the measured work

u32 g_Seed = 0x9e3779b9u;

f32 Random(f32 low, f32 high)
{
    g_Seed ^= g_Seed << 13;
    g_Seed ^= g_Seed >> 17;
    g_Seed ^= g_Seed << 5;
    return low + (high - low) * (static_cast<f32>(g_Seed >> 8) / static_cast<f32>(1u << 24));
}

// Best time over `repeats` runs of work(), in nanoseconds per element.
template <typename Work>
f64 Measure(u32 repeats, u32 elements, Work work)
{
    f64 best = 1e30;
    for (u32 r = 0; r < repeats; ++r)
    {
        const auto start = Clock::now();
        work();
        const f64 seconds = std::chrono::duration<f64>(Clock::now() - start).count();
        best = std::min(best, seconds);
    }
    return best * 1e9 / static_cast<f64>(elements);
}

void Report(const char* name, f64 scalarNs, f64 simdNs)
{
    std::printf("%-28s scalar %8.3f ns   simd %8.3f ns   x%.2f\n", name, scalarNs, simdNs, scalarNs / simdNs);
}

Affine RandomAffine()
{
    Affine a;
    for (f32& v : a.m_Values)
    {
        v = Random(-2.0f, 2.0f);
    }
    return a;
}
}  // namespace

int main(int argc, char** argv)
{
    const u32 elements = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : (1u << 20);
    const u32 repeats = argc > 2 ? static_cast<u32>(std::atoi(argv[2])) : 15;
    std::printf("backend %s, %u elements, best of %u\n", simd::LevelName(simd::ACTIVE_LEVEL), elements, repeats);

    std::vector<f32> x(elements), y(elements), z(elements), radius(elements);
    std::vector<f32> outX(elements), outY(elements), outZ(elements);
    std::vector<u32> mask(elements, 1u), rows(elements);
    std::vector<Vec3> points(elements), outPoints(elements);
    std::vector<Affine> affines(elements), composed(elements);
    std::vector<Sphere> spheres(elements), sphereOut(elements);
    for (u32 i = 0; i < elements; ++i)
    {
        x[i] = Random(-100.0f, 100.0f);
        y[i] = Random(-100.0f, 100.0f);
        z[i] = Random(-100.0f, 100.0f);
        radius[i] = Random(0.1f, 3.0f);
        points[i] = { x[i], y[i], z[i] };
        affines[i] = RandomAffine();
        spheres[i] = { points[i], radius[i] };
    }
    const Affine transform = RandomAffine();
    const Frustum frustum = ExtractFrustum(
        Multiply(Perspective(PI * 0.4f, 1.6f, 0.5f, 150.0f), LookAt({ 0, 0, 120 }, { 0, 0, 0 }, { 0, 1, 0 })));

    {  // 4x4 product chain: each result feeds the next, so the multiply latency counts
        Mat4 start;
        Mat4 b;
        for (u32 i = 0; i < 16; ++i)
        {
            b.m_Values[i] = 0.25f * static_cast<f32>(i % 5) - 0.4f;
        }
        const f64 scalarNs = Measure(repeats, elements, [&] {
            Mat4 m = start;
            for (u32 i = 0; i < elements; ++i)
            {
                m = scalar::Multiply(m, b);
                m.m_Values[0] = std::fmod(m.m_Values[0], 2.0f);
            }
            g_Sink += m.m_Values[5];
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            Mat4 m = start;
            for (u32 i = 0; i < elements; ++i)
            {
                m = Multiply(m, b);
                m.m_Values[0] = std::fmod(m.m_Values[0], 2.0f);
            }
            g_Sink += m.m_Values[5];
        });
        Report("Mat4 x Mat4 (chain)", scalarNs, simdNs);
    }
    {
        const Mat4 m = Perspective(PI * 0.4f, 1.6f, 0.5f, 150.0f);
        const f64 scalarNs = Measure(repeats, elements, [&] {
            f32 sum = 0.0f;
            for (u32 i = 0; i < elements; ++i)
            {
                const Vec4 r = scalar::Multiply(m, Vec4{ x[i], y[i], z[i], 1.0f });
                sum += r.m_X + r.m_W;
            }
            g_Sink += sum;
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            f32 sum = 0.0f;
            for (u32 i = 0; i < elements; ++i)
            {
                const Vec4 r = Multiply(m, Vec4{ x[i], y[i], z[i], 1.0f });
                sum += r.m_X + r.m_W;
            }
            g_Sink += sum;
        });
        Report("Mat4 x Vec4 (single call)", scalarNs, simdNs);
    }
    {  // many vectors, one matrix: the batch form transposes the matrix once
        const Mat4 m = Perspective(PI * 0.4f, 1.6f, 0.5f, 150.0f);
        std::vector<Vec4> in(elements), out(elements);
        for (u32 i = 0; i < elements; ++i)
        {
            in[i] = { x[i], y[i], z[i], 1.0f };
        }
        const f64 scalarNs = Measure(repeats, elements, [&] {
            scalar::TransformVec4s(m, in.data(), elements, out.data());
            g_Sink += out[elements / 2].m_X;
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            TransformVec4s(m, in.data(), elements, out.data());
            g_Sink += out[elements / 2].m_X;
        });
        Report("TransformVec4s (Vec4[])", scalarNs, simdNs);
    }
    {
        const f64 scalarNs = Measure(repeats, elements, [&] {
            scalar::TransformPoints(transform, x.data(), y.data(), z.data(), elements, outX.data(), outY.data(),
                                    outZ.data());
            g_Sink += outX[elements / 2];
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            TransformPoints(transform, x.data(), y.data(), z.data(), elements, outX.data(), outY.data(), outZ.data());
            g_Sink += outX[elements / 2];
        });
        Report("TransformPoints (SoA)", scalarNs, simdNs);
    }
    {
        const f64 scalarNs = Measure(repeats, elements, [&] {
            for (u32 i = 0; i < elements; ++i)
            {
                outPoints[i] = TransformPoint(transform, points[i]);
            }
            g_Sink += outPoints[elements / 2].m_X;
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            TransformPoints(transform, points.data(), elements, outPoints.data());
            g_Sink += outPoints[elements / 2].m_X;
        });
        Report("TransformPoints (Vec3[])", scalarNs, simdNs);
    }
    {
        const f64 scalarNs = Measure(repeats, elements, [&] {
            for (u32 i = 0; i < elements; ++i)
            {
                sphereOut[i] = scalar::TransformSphere(spheres[i], affines[i]);
            }
            g_Sink += sphereOut[elements / 2].m_Radius;
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            TransformSpheres(spheres.data(), affines.data(), elements, sphereOut.data());
            g_Sink += sphereOut[elements / 2].m_Radius;
        });
        Report("TransformSpheres", scalarNs, simdNs);
    }
    {
        const f64 scalarNs = Measure(repeats, elements, [&] {
            for (u32 i = 0; i < elements; ++i)
            {
                composed[i] = scalar::Compose(transform, affines[i]);
            }
            g_Sink += composed[elements / 2].m_Values[3];
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            ComposeAffines(transform, affines.data(), elements, composed.data());
            g_Sink += composed[elements / 2].m_Values[3];
        });
        Report("ComposeAffines", scalarNs, simdNs);
    }
    {
        const Aabb box = { { -1, -2, -3 }, { 2, 1, 4 } };
        const f64 scalarNs = Measure(repeats, elements, [&] {
            f32 sum = 0.0f;
            for (u32 i = 0; i < elements; ++i)
            {
                sum += scalar::TransformAabb(affines[i], box).m_Max.m_X;
            }
            g_Sink += sum;
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            f32 sum = 0.0f;
            for (u32 i = 0; i < elements; ++i)
            {
                sum += TransformAabb(affines[i], box).m_Max.m_X;
            }
            g_Sink += sum;
        });
        Report("TransformAabb", scalarNs, simdNs);
    }
    {
        u32 visibleScalar = 0;
        u32 visibleSimd = 0;
        const f64 scalarNs = Measure(repeats, elements, [&] {
            visibleScalar = scalar::CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), mask.data(), 1u,
                                                elements, rows.data());
            g_Sink += static_cast<f32>(visibleScalar);
        });
        const f64 simdNs = Measure(repeats, elements, [&] {
            visibleSimd = CullSpheres(frustum, x.data(), y.data(), z.data(), radius.data(), mask.data(), 1u, elements,
                                      rows.data());
            g_Sink += static_cast<f32>(visibleSimd);
        });
        Report("CullSpheres", scalarNs, simdNs);
        const bool isMismatch = simd::IS_BITWISE_EXACT && visibleScalar != visibleSimd;
        std::printf("  visible: scalar %u, simd %u%s\n", visibleScalar, visibleSimd, isMismatch ? "   <-- MISMATCH" : "");
    }
    std::printf("(sink %g)\n", static_cast<f64>(g_Sink));
    return 0;
}
