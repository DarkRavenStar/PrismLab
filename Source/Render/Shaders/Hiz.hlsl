// Source/Render/Shaders/Hiz.hlsl
// Up to four levels of the Hi-Z depth pyramid in one dispatch (maths and layout: Occlusion.h).
//
// How it works:
//   - It is done in the manner of AMD's single pass downsampler (FidelityFX SPD).
//   - One group reduces a 32 x 32 tile of the first level it writes down to 4 x 4 texels of the fourth.
//   - The first three levels are in registers and the last goes through group shared memory.
//   - So the levels need no dispatch and no barrier between them.
//   - Every texel takes the FARTHEST value of the 2 x 2 block below it, the block clamped to the level's size.
//   - The source is the depth buffer (pass 0) or the last level of the pass before.
//
// Devices:
//   - No atomics and no cross-group reads: each group only reads the source and writes its own tile.
//   - So the kernel runs the same on every device with compute.
//   - It uses 64 threads, below Vulkan's guaranteed 128.
//   - It uses 4 storage textures, Vulkan's guaranteed per-stage minimum.
//
// Bindings (SDL compute convention):
//   - Sampled texture + sampler t0 / s0 space0 (combined image sampler in SPIR-V).
//   - Read-write storage textures u0..u3 space1.
//   - Uniforms b0 space2.
//
// shader: CSBuildLevels cs

// Mirrors of GPUCuller.cpp's constants: HIZ_THREAD_GROUP_SIZE threads per side, HIZ_PASS_TILE texels of the first level per side.
#define HIZ_THREAD_GROUP_SIZE 8
#define HIZ_TEXELS_PER_THREAD 4 // per side, of the first level

struct PassParameters
{
	uint2 sourceSize;
	uint2 padding;
	// Width and height of the four levels this pass writes; 0 x 0 for a level the pass does not write (its slot is bound to a
	// spare texture that nothing reads).
	uint4 extents01; // level 0 width, height; level 1 width, height
	uint4 extents23;
};

[[vk::combinedImageSampler]] Texture2D<float> g_Source : register(t0, space0);
[[vk::combinedImageSampler]] SamplerState g_SourceSampler : register(s0, space0);
[[vk::image_format("r32f")]] [[vk::binding(0, 1)]] RWTexture2D<float> g_Level0 : register(u0, space1);
[[vk::image_format("r32f")]] [[vk::binding(1, 1)]] RWTexture2D<float> g_Level1 : register(u1, space1);
[[vk::image_format("r32f")]] [[vk::binding(2, 1)]] RWTexture2D<float> g_Level2 : register(u2, space1);
[[vk::image_format("r32f")]] [[vk::binding(3, 1)]] RWTexture2D<float> g_Level3 : register(u3, space1);
[[vk::binding(0, 2)]] ConstantBuffer<PassParameters> g_Pass : register(b0, space2);

// The identity of max(): a texel outside its level takes this, so a block at the edge takes the farthest of the texels that
// exist, exactly as the clamped block of BuildHizPyramid (it only repeats the edge texel, which max() ignores).
static const float NO_DEPTH = asfloat(0xff800000u); // -infinity

// The third level of the tile, one texel per thread, for the fourth.
groupshared float g_Third[HIZ_THREAD_GROUP_SIZE][HIZ_THREAD_GROUP_SIZE];

bool IsInside(uint2 texel, uint2 extent)
{
	return texel.x < extent.x && texel.y < extent.y;
}

[numthreads(HIZ_THREAD_GROUP_SIZE, HIZ_THREAD_GROUP_SIZE, 1)] void CSBuildLevels
(
	uint3 groupId : SV_GroupID,
	uint3 threadId : SV_GroupThreadID
)
{
	const uint2 extent0 = g_Pass.extents01.xy;
	const uint2 extent1 = g_Pass.extents01.zw;
	const uint2 extent2 = g_Pass.extents23.xy;
	const uint2 extent3 = g_Pass.extents23.zw;
	const uint2 tile = HIZ_THREAD_GROUP_SIZE * HIZ_TEXELS_PER_THREAD;
	const float2 sourceSize = float2(g_Pass.sourceSize);
	// This thread's 4 x 4 texels of the first level, its 2 x 2 of the second and its one texel of the third.
	const uint2 first = groupId.xy * tile + threadId.xy * HIZ_TEXELS_PER_THREAD;
	float level0[HIZ_TEXELS_PER_THREAD][HIZ_TEXELS_PER_THREAD];
	[unroll] for (uint y = 0; y < HIZ_TEXELS_PER_THREAD; ++y)
	{
		[unroll] for (uint x = 0; x < HIZ_TEXELS_PER_THREAD; ++x)
		{
			const uint2 texel = first + uint2(x, y);
			level0[y][x] = NO_DEPTH;

			if (IsInside(texel, extent0))
			{
				// One gather returns the four source texels around the corner the block shares, half a texel from each of their
				// centres. At the right and bottom edge of an odd size the block reaches one texel past the source, and the
				// source's sampler clamps to the edge (depth and compute-written textures get a nearest, clamping sampler), so the
				// edge texel is returned again, as the min() of BuildHizPyramid does.
				const float2 uv = (float2(texel * 2) + 1.0) / sourceSize;
				const float4 block = g_Source.GatherRed(g_SourceSampler, uv);
				level0[y][x] = max(max(block.x, block.y), max(block.z, block.w));
				g_Level0[texel] = level0[y][x];
			}
		}
	}

	const uint2 second = first / 2;
	float level1[2][2];
	[unroll] for (uint y1 = 0; y1 < 2; ++y1)
	{
		[unroll] for (uint x1 = 0; x1 < 2; ++x1)
		{
			level1[y1][x1] =
				max
				(
					max(level0[2 * y1][2 * x1], level0[2 * y1][2 * x1 + 1]),
					max(level0[2 * y1 + 1][2 * x1], level0[2 * y1 + 1][2 * x1 + 1])
				);

			const uint2 texel = second + uint2(x1, y1);

			if (IsInside(texel, extent1))
			{
				g_Level1[texel] = level1[y1][x1];
			}
		}
	}

	const uint2 third = first / 4;
	const float level2 = max(max(level1[0][0], level1[0][1]), max(level1[1][0], level1[1][1]));

	if (IsInside(third, extent2))
	{
		g_Level2[third] = level2;
	}

	g_Third[threadId.y][threadId.x] = level2;
	GroupMemoryBarrierWithGroupSync();
	const uint half = HIZ_THREAD_GROUP_SIZE / 2;

	if (threadId.x >= half || threadId.y >= half)
	{
		return;
	}

	const uint2 source = threadId.xy * 2;
	const float level3 =
		max
		(
			max(g_Third[source.y][source.x], g_Third[source.y][source.x + 1]),
			max(g_Third[source.y + 1][source.x], g_Third[source.y + 1][source.x + 1])
		);

	const uint2 fourth = groupId.xy * half + threadId.xy;

	if (IsInside(fourth, extent3))
	{
		g_Level3[fourth] = level3;
	}
}
