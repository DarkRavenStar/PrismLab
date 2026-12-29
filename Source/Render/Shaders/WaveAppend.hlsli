// Source/Render/Shaders/WaveAppend.hlsli
// The wave-level append of the compute kernels that write a list through an atomic counter.
//
// Kernels:
//   - CSSimulateWave in Particles.hlsl, one counter.
//   - CSCountWave in Cull.hlsl, one counter per bucket.
//
// How it works:
//   - Instead of one atomic add per item, the first lane of the wave adds the number of the wave's items once.
//   - Each item takes the slot of its rank among them.
//
// Needs:
//   - The wave-ops tier: WaveIsFirstLane, WaveActiveCountBits, WavePrefixCountBits, WaveReadLaneFirst.
//   - So only the *Wave kernels include it.
//
// Rule for callers:
//   - A kernel using these functions must not return early before them.
//     Every lane of the wave has to reach the wave operations.
//   - Pass isActive = false for a lane that has nothing to append.

#pragma once

// Reserves a slot of the list counted by counters[counterIndex] for each lane whose isActive is true and returns it (the value of
// the counter before the wave's add, plus the lane's rank among the active lanes). The result of a lane whose isActive is false is
// not a slot. Counts and ranks cover the lanes that run this call together: the whole wave, or the lanes of a divergent branch
// when it is called inside one (CSCountWave's per-bucket loop).
uint WaveReserveSlot(RWStructuredBuffer<uint> counters, uint counterIndex, bool isActive)
{
	const uint waveActiveCount = WaveActiveCountBits(isActive);
	uint waveFirstSlot = 0;

	if (WaveIsFirstLane())
	{
		InterlockedAdd(counters[counterIndex], waveActiveCount, waveFirstSlot);
	}

	waveFirstSlot = WaveReadLaneFirst(waveFirstSlot);

	return waveFirstSlot + WavePrefixCountBits(isActive);
}

// The slot of each lane within the counter of its bucket: the lanes of a bucket take a consecutive range from the counter of that
// bucket (the instances of a mesh are neighbours or not, the loop copes with both: one pass per distinct bucket of the wave).
// A lane whose bucket is noBucket takes nothing and gets noBucket back. The loop runs the wave operations in the divergent branch of
// one bucket at a time, so WaveReserveSlot counts the lanes of that bucket only.
uint WaveReserveBucketSlot(RWStructuredBuffer<uint> counters, uint bucket, uint noBucket)
{
	uint position = noBucket;
	bool isPending = bucket != noBucket;

	while (WaveActiveAnyTrue(isPending))
	{
		if (isPending)
		{
			const uint leaderBucket = WaveReadLaneFirst(bucket);

			if (bucket == leaderBucket)
			{
				position = WaveReserveSlot(counters, leaderBucket, true);
				isPending = false;
			}
		}
	}

	return position;
}
