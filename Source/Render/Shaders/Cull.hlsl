// Source/Render/Shaders/Cull.hlsl
// GPU frustum and Hi-Z occlusion culling and compaction (the GPU-driven capability tier), six small kernels over one resource set:
//   CSReset    zero the counters
//   CSCount    one thread per instance: visible? then pick the level of detail and count the row in its (level, mesh) bucket (one
//              atomic per row), and keep, per row, bucket and position
//   CSCountWave  the same with one atomic per bucket and wave (the wave's rows share the range it returns); used on devices with
//              the wave-ops tier, CSCount elsewhere
//   CSOffsets  one group: prefix sum over the buckets (parallel, in groupshared), write one indexed indirect draw per non-empty
//              bucket (compacted), zero-instance draws after them, and the draw count (read by vkCmdDrawIndexedIndirectCount)
//   CSScatter  one thread per instance: has a position? then write its row at bucket offset + position (no second test)
//   CSHistory  one thread per instance: remember for the next frame whether it passed frustum and occlusion tests, and count them
//   CSHistoryWave  the same with at most two atomics per wave (the wave's frustum and not-occluded counts); used on devices with the
//              wave-ops tier, CSHistory elsewhere
// "Visible" depends on the mode (g_CullParameters.mode):
//   0  frustum only: the pass bit in the mask and a sphere against six planes (the same test as render::CullInstances)
//   1  occlusion phase 1: frustum, and the instance was drawn last frame (g_History != 0): drawn without an occlusion test
//   2  occlusion phase 2: frustum, was NOT drawn in phase 1 (g_History == 0), and not hidden by the depth pyramid built from the
//      depth phase 1 drew (the Hi-Z test, a copy of Occlusion.cpp). Phase 1 and 2 together draw every instance that is in the
//      frustum and not hidden by geometry of this very frame, so the result is conservative whatever the camera did.
// Levels of detail: a mesh can carry up to LOD_COUNT - 1 simplified index ranges (MeshRecord) with an error relative to its
// bounding radius. An instance takes the coarsest level whose error, projected to the screen, stays under lodMaxErrorPixels;
// the bucket of (level, mesh slot) is level * meshSlotCount + mesh slot, so level 0 (the full meshes, and every mesh with one
// level only) fills the first meshSlotCount buckets exactly like a cull without levels.
// The order of rows inside a bucket is not deterministic (atomics); the SET of rows per mesh is.
// CullParameters is mirrored by GPUCullParameters in GPUCuller.h (the one definition, with size and offset checks).
// Resource slots follow SDL GPU's compute convention: sampled textures t0.. space0 then read-only storage buffers (the numbering
// continues: the 12 pyramid levels are t0..t11, the buffers t12, t13), read-write storage u0.. space1, uniform buffers b0.. space2.
//
// shader: CSReset cs
// shader: CSCount cs
// shader: CSCountWave cs vulkan1.3
// shader: CSOffsets cs
// shader: CSScatter cs
// shader: CSHistory cs
// shader: CSHistoryWave cs

// CullRecord (m_Sphere: world-space centre and radius; m_Mesh: mesh pool slot; m_PassMask: pass mask, 0 = free row), MeshRecord
// and DrawIndexedArguments (VkDrawIndexedIndirectCommand, SDL_GPUIndexedIndirectDrawCommand) come from the C++ structs
// (RenderTables.h, Device.h): metagen writes them to GpuStructs.generated.hlsli.
#include "GpuStructs.generated.hlsli"

struct CullParameters
{
	float4 planes[6];
	float4 viewProjectionRows[4]; // row-major view-projection
	uint instanceCount;
	uint meshSlotCount;
	uint passBit;
	uint mode;
	uint depthWidth; // depth buffer size in pixels
	uint depthHeight;
	uint levelCount; // pyramid levels in use
	float depthBias; // OcclusionSettings::m_DepthBias
	float3 cameraPosition;
	// pixels one world unit covers at distance 1: viewport height * projection[1][1] / 2
	float pixelsPerWorldUnit;
	float lodMaxErrorPixels; // 0 = always the full mesh
	uint pad0;
	uint pad1;
	uint pad2;
};

static const uint MODE_FRUSTUM = 0;
static const uint MODE_PHASE_1 = 1;
static const uint MODE_PHASE_2 = 2;
static const uint HIZ_BASE_SHIFT = 1;
// Occlusion.h: a sphere needing more texels per axis counts as visible
static const int HIZ_MAX_SAMPLES_PER_AXIS = 4;
// The state buffer: one count and one offset per mesh slot, then the extra words (GPUCuller.h holds the same numbers).
static const uint STATE_WORDS_PER_SLOT = 2;
// Levels per mesh, full mesh included (RenderTables.h MAX_GPU_LOD_COUNT).
static const uint LOD_COUNT = 4;
// A level is only picked when the sphere's nearest point is farther than this in front of the camera (world units).
static const float LOD_MIN_NEAR_DEPTH = 1e-3;
// CSOffsets threads (GPUCuller.cpp CULL_OFFSETS_THREADS)
static const uint OFFSETS_GROUP_SIZE = 256;
static const uint STATE_EXTRA_WORDS = 4;
static const uint STATE_TOTAL = 0; // the extra words, counted from the end of the offsets
static const uint STATE_FRUSTUM_COUNT = 1;
static const uint STATE_NOT_OCCLUDED_COUNT = 2;
static const uint STATE_DRAW_COUNT = 3;
static const uint NOT_IN_BUCKET = 0xffffffffu; // g_BucketPositions of a row the phase does not draw

#define HIZ_LEVEL(n)                                                                      \
	[[vk::combinedImageSampler]] Texture2D<float> g_HizLevel ## n : register(t ## n, space0); \
	[[vk::combinedImageSampler]] SamplerState g_HizSampler ## n : register(s ## n, space0)
HIZ_LEVEL(0);
HIZ_LEVEL(1);
HIZ_LEVEL(2);
HIZ_LEVEL(3);
HIZ_LEVEL(4);
HIZ_LEVEL(5);
HIZ_LEVEL(6);
HIZ_LEVEL(7);
HIZ_LEVEL(8);
HIZ_LEVEL(9);
HIZ_LEVEL(10);
HIZ_LEVEL(11);

[[vk::binding(12, 0)]] StructuredBuffer<CullRecord> g_CullRecords : register(t12, space0);
[[vk::binding(13, 0)]] StructuredBuffer<MeshRecord> g_MeshRecords : register(t13, space0);
// State layout: counts[bucketCount], offsets[bucketCount], total, frustum count, not-occluded count, draw count (the count
// buffer of the indirect-count draw).
[[vk::binding(0, 1)]] RWStructuredBuffer<uint> g_State : register(u0, space1);
[[vk::binding(1, 1)]] RWStructuredBuffer<uint> g_VisibleRows : register(u1, space1);
[[vk::binding(2, 1)]] RWStructuredBuffer<DrawIndexedArguments> g_DrawArguments : register(u2, space1);
// per instance row: 1 = drawn / visible last frame
[[vk::binding(3, 1)]] RWStructuredBuffer<uint> g_History : register(u3, space1);
// Per instance row (two words: bucket, position), written by CSCount and read by CSScatter of the same phase.
[[vk::binding(4, 1)]] RWStructuredBuffer<uint> g_BucketPositions : register(u4, space1);
[[vk::binding(0, 2)]] ConstantBuffer<CullParameters> g_CullParameters : register(b0, space2);

// Where the extra word `word` (STATE_TOTAL ...) is in the state buffer.
uint BucketCount()
{
	return g_CullParameters.meshSlotCount * LOD_COUNT;
}

uint StateExtraWord(uint word)
{
	return BucketCount() * STATE_WORDS_PER_SLOT + word;
}

// The index range of level `lod` (1 .. LOD_COUNT - 1) of a mesh: x first index, y index count. Kept as uint: a float holds
// integers exactly only up to 2^24.
uint2 LodRange(MeshRecord mesh, uint lod)
{
	if (lod == 1)
	{
		return uint2(mesh.m_Lod1FirstIndex, mesh.m_Lod1IndexCount);
	}

	if (lod == 2)
	{
		return uint2(mesh.m_Lod2FirstIndex, mesh.m_Lod2IndexCount);
	}

	return uint2(mesh.m_Lod3FirstIndex, mesh.m_Lod3IndexCount);
}

// The error of level `lod` (1 .. LOD_COUNT - 1) relative to the bounding radius.
float LodError(MeshRecord mesh, uint lod)
{
	if (lod == 1)
	{
		return mesh.m_Lod1Error;
	}

	return lod == 2 ? mesh.m_Lod2Error : mesh.m_Lod3Error;
}

// The coarsest level whose projected error stays under lodMaxErrorPixels (a copy of render::SelectLODByErrors; the errors grow
// with the level, so the first level over the limit ends the search). 0 when the mesh has one level only.
uint SelectLevel(CullRecord record)
{
	uint level = 0;

	if (g_CullParameters.lodMaxErrorPixels <= 0.0)
	{
		return level;
	}

	if (record.m_Mesh >= g_CullParameters.meshSlotCount)
	{
		return level;
	}

	const MeshRecord mesh = g_MeshRecords[record.m_Mesh];
	// The depth along the view axis (the w of the clip position, what the projection divides by): the sphere's nearest point is
	// `radius` closer. A sphere that reaches the camera plane has no usable distance, so it keeps the full mesh.
	const float viewDepth = dot(g_CullParameters.viewProjectionRows[3], float4(record.m_Sphere.xyz, 1.0));

	const float nearestDepth = viewDepth - record.m_Sphere.w;

	if (nearestDepth <= LOD_MIN_NEAR_DEPTH)
	{
		return level;
	}

	// pixels of error per unit of relative error: world radius over the nearest depth, in pixels
	const float pixelsPerError = record.m_Sphere.w / nearestDepth * g_CullParameters.pixelsPerWorldUnit;

	for (uint k = 1; k < LOD_COUNT && k <= mesh.m_LodCount; ++k)
	{
		if (LodError(mesh, k) * pixelsPerError > g_CullParameters.lodMaxErrorPixels)
		{
			break;
		}

		level = k;
	}

	return level;
}

bool IsInFrustum(CullRecord record)
{
	if ((record.m_PassMask & g_CullParameters.passBit) == 0)
	{
		return false;
	}

	bool inside = true;

	for (uint p = 0; p < 6; ++p)
	{
		const float4 plane = g_CullParameters.planes[p];
		inside = inside && (dot(plane.xyz, record.m_Sphere.xyz) + plane.w + record.m_Sphere.w >= 0.0);
	}

	return inside;
}

// Farthest depth stored in texel (x, y) of pyramid level `level` (x, y clamped to the level).
float HizTexel(uint level, uint x, uint y)
{
	const uint shift = level + HIZ_BASE_SHIFT;
	const uint block = 1u << shift;
	const uint2 extent = uint2
	(
		max(1u, (g_CullParameters.depthWidth + block - 1) >> shift),
		max(1u, (g_CullParameters.depthHeight + block - 1) >> shift)
	);

	const uint2 texel = min(uint2(x, y), extent - 1);
	const float2 uv = (float2(texel) + 0.5) / float2(extent);

	switch (level)
	{
		case 0: return g_HizLevel0.SampleLevel(g_HizSampler0, uv, 0);
		case 1: return g_HizLevel1.SampleLevel(g_HizSampler1, uv, 0);
		case 2: return g_HizLevel2.SampleLevel(g_HizSampler2, uv, 0);
		case 3: return g_HizLevel3.SampleLevel(g_HizSampler3, uv, 0);
		case 4: return g_HizLevel4.SampleLevel(g_HizSampler4, uv, 0);
		case 5: return g_HizLevel5.SampleLevel(g_HizSampler5, uv, 0);
		case 6: return g_HizLevel6.SampleLevel(g_HizSampler6, uv, 0);
		case 7: return g_HizLevel7.SampleLevel(g_HizSampler7, uv, 0);
		case 8: return g_HizLevel8.SampleLevel(g_HizSampler8, uv, 0);
		case 9: return g_HizLevel9.SampleLevel(g_HizSampler9, uv, 0);
		case 10: return g_HizLevel10.SampleLevel(g_HizSampler10, uv, 0);
		default: return g_HizLevel11.SampleLevel(g_HizSampler11, uv, 0);
	}
}

// The Hi-Z test of Occlusion.cpp (ProjectSphere, SelectHizLevel, HizFarthestDepth, IsSphereOccluded).
bool IsOccluded(float4 sphere)
{
	if (g_CullParameters.levelCount == 0)
	{
		// no pyramid: nothing can hide the sphere, and the bound level slots hold nothing that was ever written
		return false;
	}

	float2 minPixel = float2(1e30, 1e30);
	float2 maxPixel = float2(-1e30, -1e30);
	float nearest = 1e30;
	const float2 depthSize = float2(g_CullParameters.depthWidth, g_CullParameters.depthHeight);

	for (uint corner = 0; corner < 8; ++corner)
	{
		const float4 position = float4
		(
			sphere.x + ((corner & 1) != 0 ? sphere.w : -sphere.w),
			sphere.y + ((corner & 2) != 0 ? sphere.w : -sphere.w),
			sphere.z + ((corner & 4) != 0 ? sphere.w : -sphere.w),
			1.0
		);

		const float4 clip = float4
		(
			dot(g_CullParameters.viewProjectionRows[0], position),
			dot(g_CullParameters.viewProjectionRows[1], position),
			dot(g_CullParameters.viewProjectionRows[2], position),
			dot(g_CullParameters.viewProjectionRows[3], position)
		);

		if (clip.w <= 1e-6)
		{
			return false; // reaches the camera plane: cannot be tested, counts as visible
		}

		const float inverseW = 1.0 / clip.w;
		const float2 pixel =
			float2((clip.x * inverseW * 0.5 + 0.5) * depthSize.x, (0.5 - clip.y * inverseW * 0.5) * depthSize.y);

		minPixel = min(minPixel, pixel);
		maxPixel = max(maxPixel, pixel);
		nearest = min(nearest, clip.z * inverseW);
	}

	nearest = max(nearest, 0.0);
	const int2 lastPixel = int2(g_CullParameters.depthWidth, g_CullParameters.depthHeight) - 1;
	const int2 minTexel = clamp(int2(floor(minPixel)), int2(0, 0), lastPixel);
	const int2 maxTexel = clamp(int2(floor(maxPixel)), int2(0, 0), lastPixel);
	uint level = 0;

	while (level + 1 < g_CullParameters.levelCount)
	{
		const uint shift = level + HIZ_BASE_SHIFT;
		const int2 span = (maxTexel >> shift) - (minTexel >> shift);

		if (span.x <= 1 && span.y <= 1)
		{
			break;
		}

		++level;
	}

	const uint shift = level + HIZ_BASE_SHIFT;
	const int2 texels = (maxTexel >> shift) - (minTexel >> shift) + 1;

	if (texels.x > HIZ_MAX_SAMPLES_PER_AXIS || texels.y > HIZ_MAX_SAMPLES_PER_AXIS)
	{
		return false; // the pyramid was cut short (fewer levels): bounded work, counted as visible
	}

	float farthest = 0.0;

	for (int y = minTexel.y >> shift; y <= (maxTexel.y >> shift); ++y)
	{
		for (int x = minTexel.x >> shift; x <= (maxTexel.x >> shift); ++x)
		{
			farthest = max(farthest, HizTexel(level, uint(x), uint(y)));
		}
	}

	return nearest > farthest + g_CullParameters.depthBias;
}

bool IsVisible(CullRecord record, uint row)
{
	if (!IsInFrustum(record))
	{
		return false;
	}

	if (g_CullParameters.mode == MODE_PHASE_1)
	{
		return g_History[row] != 0;
	}

	if (g_CullParameters.mode == MODE_PHASE_2)
	{
		return g_History[row] == 0 && !IsOccluded(record.m_Sphere);
	}

	return true;
}

[numthreads(64, 1, 1)] void CSReset(uint3 id : SV_DispatchThreadID)
{
	if (id.x < StateExtraWord(STATE_EXTRA_WORDS))
	{
		g_State[id.x] = 0;
	}
}

// The bucket of a visible row: its level and mesh slot. NOT_IN_BUCKET for a row that is not visible or names a mesh slot the
// table does not have (never indexes g_MeshRecords out of range; the level is only picked for visible rows).
uint BucketOf(CullRecord record, bool isVisible)
{
	if (!isVisible || record.m_Mesh >= g_CullParameters.meshSlotCount)
	{
		return NOT_IN_BUCKET;
	}

	return SelectLevel(record) * g_CullParameters.meshSlotCount + record.m_Mesh;
}

void StoreBucketPosition(uint row, uint bucket, uint position)
{
	g_BucketPositions[row * 2] = bucket;
	g_BucketPositions[row * 2 + 1] = position;
}

// Portable count: one atomic per visible row.
[numthreads(64, 1, 1)] void CSCount(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= g_CullParameters.instanceCount)
	{
		return;
	}

	const CullRecord record = g_CullRecords[id.x];
	const uint bucket = BucketOf(record, IsVisible(record, id.x));
	uint position = NOT_IN_BUCKET;

	if (bucket != NOT_IN_BUCKET)
	{
		InterlockedAdd(g_State[bucket], 1, position);
	}

	// Written for every row, so nothing of an earlier phase or frame is left for CSScatter.
	StoreBucketPosition(id.x, bucket, position);
}

	// The same with one atomic per distinct bucket of the wave (devices with the wave-ops tier, selected by GPUCuller.cpp).
	[numthreads(64, 1, 1)] void CSCountWave(uint3 id : SV_DispatchThreadID)
{
	// No early return: the wave operations below need every lane of the wave to reach them.
	const bool isRow = id.x < g_CullParameters.instanceCount;
	uint bucket = NOT_IN_BUCKET;

	if (isRow)
	{
		const CullRecord record = g_CullRecords[id.x];
		bucket = BucketOf(record, IsVisible(record, id.x));
	}

	// The lanes of a bucket take a consecutive range from the counter (instances of a mesh are neighbours or not, the loop copes
	// with both: at most one pass per distinct bucket).
	uint position = NOT_IN_BUCKET;
	bool isPending = bucket != NOT_IN_BUCKET;

	while (WaveActiveAnyTrue(isPending))
	{
		if (isPending)
		{
			const uint leaderBucket = WaveReadLaneFirst(bucket);

			if (bucket == leaderBucket)
			{
				const uint rank = WavePrefixCountBits(true);
				const uint laneCount = WaveActiveCountBits(true); // the lanes of this bucket
				uint first = 0;

				if (WaveIsFirstLane())
				{
					InterlockedAdd(g_State[leaderBucket], laneCount, first);
				}

				position = WaveReadLaneFirst(first) + rank;
				isPending = false;
			}
		}
	}

	if (isRow)
	{
		StoreBucketPosition(id.x, bucket, position);
	}
}

// Per bucket of the draws: the mesh's index range at that level.
DrawIndexedArguments MakeDraw(uint bucket, uint count, uint firstInstance)
{
	const uint mesh = bucket % g_CullParameters.meshSlotCount;
	const uint lod = bucket / g_CullParameters.meshSlotCount;
	const MeshRecord record = g_MeshRecords[mesh];
	DrawIndexedArguments args;
	args.m_IndexCount = record.m_IndexCount;
	args.m_FirstIndex = record.m_FirstIndex;

	if (lod > 0)
	{
		const uint2 range = LodRange(record, lod);
		args.m_FirstIndex = range.x;
		args.m_IndexCount = range.y;
	}

	args.m_InstanceCount = count;
	args.m_VertexOffset = record.m_BaseVertex;
	args.m_FirstInstance = firstInstance;

	return args;
}

// One value per thread for the scan in CSOffsets: x rows before it, y draws before it.
groupshared uint2 g_Scan[OFFSETS_GROUP_SIZE];

// Each thread takes a run of consecutive buckets; the runs are scanned in groupshared (log2 steps), then every thread writes its
// offsets and draws. Draws are compacted in bucket order, so the order of the draws is the order of the serial version.
[numthreads(OFFSETS_GROUP_SIZE, 1, 1)] void CSOffsets(uint3 id : SV_GroupThreadID)
{
	const uint buckets = BucketCount();
	const uint run = (buckets + OFFSETS_GROUP_SIZE - 1) / OFFSETS_GROUP_SIZE;
	const uint begin = min(id.x * run, buckets);
	const uint end = min(begin + run, buckets);

	uint2 total = uint2(0, 0);

	for (uint b = begin; b < end; ++b)
	{
		const uint count = g_State[b];
		const MeshRecord mesh = g_MeshRecords[b % g_CullParameters.meshSlotCount];
		total += uint2(count, (mesh.m_IsValid != 0 && count > 0) ? 1u : 0u);
	}

	g_Scan[id.x] = total;
	GroupMemoryBarrierWithGroupSync();

	// Hillis-Steele inclusive scan
	for (uint stride = 1; stride < OFFSETS_GROUP_SIZE; stride <<= 1)
	{
		const uint2 added = id.x >= stride ? g_Scan[id.x - stride] : uint2(0, 0);
		GroupMemoryBarrierWithGroupSync();
		g_Scan[id.x] += added;
		GroupMemoryBarrierWithGroupSync();
	}

	uint2 running = g_Scan[id.x] - total; // exclusive

	for (uint bucket = begin; bucket < end; ++bucket)
	{
		const uint count = g_State[bucket];
		g_State[buckets + bucket] = running.x;
		const MeshRecord mesh = g_MeshRecords[bucket % g_CullParameters.meshSlotCount];

		if (mesh.m_IsValid != 0 && count > 0)
		{
			g_DrawArguments[running.y] = MakeDraw(bucket, count, running.x);
			running.y += 1;
		}

		running.x += count;
	}

	// Without a count buffer every bucket is drawn: the tail draws nothing.
	const uint drawCount = g_Scan[OFFSETS_GROUP_SIZE - 1].y;

	for (uint d = drawCount + id.x; d < buckets; d += OFFSETS_GROUP_SIZE)
	{
		DrawIndexedArguments empty;
		empty.m_IndexCount = 0;
		empty.m_InstanceCount = 0;
		empty.m_FirstIndex = 0;
		empty.m_VertexOffset = 0;
		empty.m_FirstInstance = 0;
		g_DrawArguments[d] = empty;
	}

	if (id.x == 0)
	{
		g_State[StateExtraWord(STATE_TOTAL)] = g_Scan[OFFSETS_GROUP_SIZE - 1].x;
		g_State[StateExtraWord(STATE_DRAW_COUNT)] = drawCount;
	}
}

	// Places the rows CSCount counted. The visibility test is not repeated, so the placed rows are exactly the counted ones.
	[numthreads(64, 1, 1)] void CSScatter(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= g_CullParameters.instanceCount)
	{
		return;
	}

	const uint position = g_BucketPositions[id.x * 2 + 1];

	if (position != NOT_IN_BUCKET)
	{
		const uint bucket = g_BucketPositions[id.x * 2];
		g_VisibleRows[g_State[BucketCount() + bucket] + position] = id.x;
	}
}

// Runs after phase 2 with the final pyramid, over every row: history = in the frustum and not hidden. The state words
// STATE_FRUSTUM_COUNT and STATE_NOT_OCCLUDED_COUNT count the frustum-visible and the not-hidden rows (their difference is the
// occluded count of the statistics).
[numthreads(64, 1, 1)] void CSHistory(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= g_CullParameters.instanceCount)
	{
		return;
	}

	const CullRecord record = g_CullRecords[id.x];
	uint remembered = 0;

	if (IsInFrustum(record))
	{
		uint previous;
		InterlockedAdd(g_State[StateExtraWord(STATE_FRUSTUM_COUNT)], 1, previous);

		if (!IsOccluded(record.m_Sphere))
		{
			remembered = 1;
			InterlockedAdd(g_State[StateExtraWord(STATE_NOT_OCCLUDED_COUNT)], 1, previous);
		}
	}

	g_History[id.x] = remembered;
}

	// CSHistory with one atomic per counter and wave instead of one per row (devices with the wave-ops tier, selected by GPUCuller.cpp;
	// same bindings and dispatch). Only subgroup basic and ballot operations (WaveActiveCountBits, WaveIsFirstLane), the ones the
	// Vulkan device probe requires, so it is an ordinary entry: shader model 6.0 and Vulkan 1.1.
	[numthreads(64, 1, 1)] void CSHistoryWave(uint3 id : SV_DispatchThreadID)
{
	// No early return: the wave operations below need every lane of the wave to reach them; rows past the end count as false.
	const bool isRow = id.x < g_CullParameters.instanceCount;
	bool inFrustum = false;
	bool notOccluded = false;

	if (isRow)
	{
		const CullRecord record = g_CullRecords[id.x];
		inFrustum = IsInFrustum(record);

		if (inFrustum)
		{
			notOccluded = !IsOccluded(record.m_Sphere);
		}

		g_History[id.x] = notOccluded ? 1u : 0u;
	}

	const uint frustumCount = WaveActiveCountBits(inFrustum);
	const uint notOccludedCount = WaveActiveCountBits(notOccluded);

	if (WaveIsFirstLane())
	{
		uint previous;

		if (frustumCount != 0)
		{
			InterlockedAdd(g_State[StateExtraWord(STATE_FRUSTUM_COUNT)], frustumCount, previous);
		}

		if (notOccludedCount != 0)
		{
			InterlockedAdd(g_State[StateExtraWord(STATE_NOT_OCCLUDED_COUNT)], notOccludedCount, previous);
		}
	}
}
