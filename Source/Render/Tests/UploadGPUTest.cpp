// Source/Render/Tests/UploadGPUTest.cpp
// Uploads through the device's upload ring, per backend, read back and compared byte for byte:
//   - a 4096x4096 RGBA8 mip chain (mip 0 alone is 64 MiB, twice the ring): it must reach the GPU in bands, not be dropped;
//   - one buffer uploaded 20 times in one frame, each upload larger than half the ring, so the ring is recycled 20 times
//     (native Vulkan ran out of command buffers after 16 recycles);
//   - an RGBA16F texture read back at 8 bytes per pixel (SDL GPU read back 4) and given a sampler (SDL GPU gave none);
//   - a BC7 mip chain with block-unaligned mips (20x12, 10x6, 5x3, ...), mip 0 read back (native Vulkan passed the pixel
//     width as bufferRowLength, which the copy rules forbid for a width that is not a whole number of blocks);
//   - uploads to destroyed (stale) buffers and textures: skipped, the frame still completes (SDL GPU passed NULL to the
//     driver);
//   - a range past the end of a buffer, for an upload and for a readback: refused, no out-of-range copy is recorded;
//   - an upload to a size, mip or layer the texture does not have: refused, no copy is queued;
//   - a readback whose source was destroyed: EndFrame returns false and its destination is empty.
//   prismlab_render_upload_gpu_tests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "GPUTestSupport.h"

#include "Render/Device.h"
#include "Render/IBL.h" // CUBE_FACE_COUNT
#include "Render/TextureUploadRegions.h"

namespace
{
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	constexpr u32 LARGE_TEXTURE_SIZE = 4096;
	// more than the 16 command buffers native Vulkan has per frame
	constexpr u32 RING_RECYCLE_COUNT = 20;
	// SDL GPU cycles to a fresh transfer buffer on every recycle and frees them only after the frame: a few show the path
	// without holding 20 x 32 MiB of upload memory.
	constexpr u32 SDL_RING_RECYCLE_COUNT = 4;
	// two never share the ring: every upload recycles it
	constexpr u32 RECYCLE_UPLOAD_BYTES = render::UPLOAD_RING_BYTES / 2 + 1024;
	constexpr u32 SMALL_TEXTURE_SIZE = 4;
	constexpr u32 BC7_WIDTH = 20; // 5 x 3 blocks; mip 1 is 10x6, not a whole number of blocks wide
	constexpr u32 BC7_HEIGHT = 12;
	constexpr u32 BC7_MIP_COUNT = 5; // 20x12, 10x6, 5x3, 2x1, 1x1
	u32 g_FailureCount = 0;
	bool g_HasSkippedSection = false; // a section that could not run on this device: the exit code says skipped

	void Check(bool isOk, const char* what)
	{
		std::printf("  %s: %s\n", what, isOk ? "ok" : "FAIL");
		g_FailureCount += isOk ? 0u : 1u;
	}

	// A pixel that says where it is: x and y in the low bytes, their high bits in the third byte, the mip in the fourth.
	void FillLevelPattern(std::vector<u8>& pixels, u32 width, u32 height, u32 mip)
	{
		pixels.resize(static_cast<size_t>(width) * height * 4);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				u8* pixel = &pixels[(static_cast<size_t>(y) * width + x) * 4];
				pixel[0] = static_cast<u8>(x);
				pixel[1] = static_cast<u8>(y);
				pixel[2] = static_cast<u8>((x >> 8) | ((y >> 8) << 4));
				pixel[3] = static_cast<u8>(mip);
			}
		}
	}

	void TestLargeMipChain(render::Device& device)
	{
		std::printf("4096x4096 RGBA8 mip chain through a %u MiB ring\n", render::UPLOAD_RING_BYTES / (1024 * 1024));

		u32 mipCount = 1;

		while ((LARGE_TEXTURE_SIZE >> mipCount) > 0)
		{
			++mipCount;
		}

		const render::TextureHandle texture = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestLarge",
				.m_Width = LARGE_TEXTURE_SIZE,
				.m_Height = LARGE_TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA8,
				.m_MipLevels = mipCount,
				.m_IsSampledOnly = true,
			}
		);

		Check(!core::IsNullHandle(texture), "texture created");

		if (core::IsNullHandle(texture) || !render::BeginFrame(device))
		{
			Check(false, "frame begun");
			render::DestroyTexture(device, texture);

			return;
		}

		std::vector<u8> pixels;
		std::vector<u8> mip0;
		bool isEveryLevelAccepted = true;

		for (u32 mip = 0; mip < mipCount; ++mip)
		{
			const u32 size = LARGE_TEXTURE_SIZE >> mip;
			FillLevelPattern(pixels, size, size, mip);
			isEveryLevelAccepted = render::UploadToTextureLevel
								   (
									   device,
									   texture,
									   pixels.data(),
									   static_cast<u32>(pixels.size()),
									   size,
									   size,
									   mip,
									   0
								   ) &&
				isEveryLevelAccepted;

			if (mip == 0)
			{
				mip0.swap(pixels);
			}
		}

		Check(isEveryLevelAccepted, "every level accepted (mip 0 is larger than the ring)");
		std::vector<u8> readback;
		Check(render::EndFrame(device, texture, &readback), "frame submitted");
		Check(readback.size() == mip0.size(), "readback is 4096 x 4096 x 4 bytes");

		if (readback.size() == mip0.size())
		{
			// One row per band edge, and the whole level.
			const size_t rowBytes = static_cast<size_t>(LARGE_TEXTURE_SIZE) * 4;
			const u32 bandRows = render::UPLOAD_RING_BYTES / static_cast<u32>(rowBytes);
			bool areBandEdgesEqual = true;

			for (u32 row = 0; row < LARGE_TEXTURE_SIZE; row += bandRows)
			{
				const u32 rows[2] = { row, row + bandRows - 1 };

				for (const u32 edge : rows)
				{
					areBandEdgesEqual =
						areBandEdgesEqual &&
						std::memcmp(&readback[edge * rowBytes], &mip0[edge * rowBytes], rowBytes) == 0;
				}
			}

			Check(areBandEdgesEqual, "the first and last row of every band read back as uploaded");
			Check(std::memcmp(readback.data(), mip0.data(), mip0.size()) == 0, "mip 0 reads back as uploaded");
		}

		render::DestroyTexture(device, texture);
	}

	void TestManyRingRecycles(render::Device& device)
	{
		const u32 recycleCount =
			device.m_Backend == render::DeviceBackend::VULKAN ? RING_RECYCLE_COUNT : SDL_RING_RECYCLE_COUNT;
		std::printf("%u ring recycles in one frame\n", recycleCount);
		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "UploadTestRecycles",
				.m_Size = RECYCLE_UPLOAD_BYTES,
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);

		if (core::IsNullHandle(buffer) || !render::BeginFrame(device))
		{
			Check(false, "buffer created and frame begun");
			render::DestroyBuffer(device, buffer);

			return;
		}

		std::vector<u8> data(RECYCLE_UPLOAD_BYTES);
		bool isEveryUploadAccepted = true;

		for (u32 upload = 0; upload < recycleCount; ++upload)
		{
			for (size_t i = 0; i < data.size(); ++i)
			{
				data[i] = static_cast<u8>(i * 7 + upload);
			}

			isEveryUploadAccepted =
				render::UploadToBuffer(device, buffer, 0, data.data(), static_cast<u32>(data.size())) &&
				isEveryUploadAccepted;
		}

		Check(isEveryUploadAccepted, "every upload accepted");
		Check(device.m_RingFlushesThisFrame >= recycleCount - 1, "the ring was recycled between the uploads");

		std::vector<u8> readback;
		render::QueueBufferReadback(device, buffer, RECYCLE_UPLOAD_BYTES, &readback);
		Check(render::EndFrame(device, {}, nullptr), "frame submitted");
		Check(readback == data, "the buffer holds the last upload");
		render::DestroyBuffer(device, buffer);
	}

	void TestHalfFloatTarget(render::Device& device)
	{
		std::printf("RGBA16F texture: readback size and sampler\n");
		const render::TextureHandle texture = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestHalf",
				.m_Width = SMALL_TEXTURE_SIZE,
				.m_Height = SMALL_TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA16F,
			}
		);

		if (core::IsNullHandle(texture) || !render::BeginFrame(device))
		{
			Check(false, "texture created and frame begun");
			render::DestroyTexture(device, texture);

			return;
		}

		if (device.m_Backend == render::DeviceBackend::SDL_GPU)
		{
			const render::TextureResource* record = core::FindHandlePoolItem(device.m_Textures, texture);
			Check(record != nullptr && record->m_Sampler != nullptr, "an RGBA16F colour target has a sampler");
		}

		const u32 bytes =
			static_cast<u32>(render::TextureLevelBytes(render::TextureFormat::RGBA16F, SMALL_TEXTURE_SIZE, SMALL_TEXTURE_SIZE));

		std::vector<u8> pixels(bytes);

		for (u32 i = 0; i < bytes / 2; ++i)
		{
			// 1.0 and the halves just above it: finite, distinct
			const u16 half = static_cast<u16>(0x3c00u + i);

			std::memcpy(&pixels[i * 2], &half, sizeof half);
		}

		Check
		(
			render::UploadToTextureLevel(device, texture, pixels.data(), bytes, SMALL_TEXTURE_SIZE, SMALL_TEXTURE_SIZE, 0, 0),
			"upload accepted"
		);

		std::vector<u8> readback;
		Check(render::EndFrame(device, texture, &readback), "frame submitted");
		Check(readback.size() == bytes, "readback is 8 bytes per pixel");
		Check(readback == pixels, "pixels read back as uploaded");
		render::DestroyTexture(device, texture);
	}

	void TestBlockCompressedMips(render::Device& device)
	{
		if (!device.m_Capabilities.m_SupportsBC7)
		{
			std::printf("BC7 mip chain: skipped, the device does not sample BC7\n");
			g_HasSkippedSection = true;

			return;
		}

		std::printf("BC7 mip chain with block-unaligned mips\n");
		const render::TextureHandle texture = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestBc7",
				.m_Width = BC7_WIDTH,
				.m_Height = BC7_HEIGHT,
				.m_Format = render::TextureFormat::BC7,
				.m_MipLevels = BC7_MIP_COUNT,
				.m_IsSampledOnly = true,
			}
		);

		if (core::IsNullHandle(texture) || !render::BeginFrame(device))
		{
			Check(false, "texture created and frame begun");
			render::DestroyTexture(device, texture);

			return;
		}

		std::vector<u8> mip0;
		bool isEveryLevelAccepted = true;

		for (u32 mip = 0; mip < BC7_MIP_COUNT; ++mip)
		{
			const u32 width = std::max(1u, BC7_WIDTH >> mip);
			const u32 height = std::max(1u, BC7_HEIGHT >> mip);
			std::vector<u8> blocks(static_cast<size_t>(render::TextureLevelBytes(render::TextureFormat::BC7, width, height)));

			for (size_t i = 0; i < blocks.size(); ++i)
			{
				// any bytes are a valid BC7 block (mode bits decide)
				blocks[i] = static_cast<u8>(i * 13 + mip);
			}

			isEveryLevelAccepted = render::UploadToTextureLevel
								   (
									   device,
									   texture,
									   blocks.data(),
									   static_cast<u32>(blocks.size()),
									   width,
									   height,
									   mip,
									   0
								   ) &&
				isEveryLevelAccepted;

			if (mip == 0)
			{
				mip0 = blocks;
			}
		}

		Check(isEveryLevelAccepted, "every level accepted");
		std::vector<u8> readback;
		Check(render::EndFrame(device, texture, &readback), "frame submitted");
		Check(readback == mip0, "mip 0 blocks read back as uploaded");
		render::DestroyTexture(device, texture);
	}

	void TestStaleDestinations(render::Device& device)
	{
		std::printf("uploads to destroyed buffers and textures\n");
		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "UploadTestStale",
				.m_Size = 256,
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);

		const render::TextureHandle texture = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestStaleTexture",
				.m_Width = SMALL_TEXTURE_SIZE,
				.m_Height = SMALL_TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA8,
				.m_IsSampledOnly = true,
			}
		);

		if (!render::BeginFrame(device))
		{
			Check(false, "frame begun");
			render::DestroyBuffer(device, buffer);
			render::DestroyTexture(device, texture);

			return;
		}

		const u8 bytes[256] = {};
		// Queued while alive, destroyed before the copy pass runs: the copy must be skipped.
		Check(render::UploadToBuffer(device, buffer, 0, bytes, sizeof bytes), "an upload to a live buffer is accepted");
		Check
		(
			render::UploadToTextureLevel
			(
				device,
				texture,
				bytes,
				SMALL_TEXTURE_SIZE * SMALL_TEXTURE_SIZE * 4,
				SMALL_TEXTURE_SIZE,
				SMALL_TEXTURE_SIZE,
				0,
				0
			),
			"an upload to a live texture is accepted"
		);

		render::DestroyBuffer(device, buffer);
		render::DestroyTexture(device, texture);
		// Already stale when the upload is asked for.
		Check(!render::UploadToBuffer(device, buffer, 0, bytes, sizeof bytes), "an upload to a destroyed buffer is refused");
		Check
		(
			!render::UploadToTextureLevel
			(
				device,
				texture,
				bytes,
				SMALL_TEXTURE_SIZE * SMALL_TEXTURE_SIZE * 4,
				SMALL_TEXTURE_SIZE,
				SMALL_TEXTURE_SIZE,
				0,
				0
			),
			"an upload to a destroyed texture is refused"
		);

		Check(render::EndFrame(device, {}, nullptr), "the frame completes");
	}

	void TestLevelsTheTextureDoesNotHave(render::Device& device)
	{
		std::printf("uploads to levels a texture does not have\n");
		const render::TextureHandle flat = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestLevels",
				.m_Width = SMALL_TEXTURE_SIZE,
				.m_Height = SMALL_TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA8,
				.m_IsSampledOnly = true,
			}
		);

		const render::TextureHandle cube = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestCubeLevels",
				.m_Width = SMALL_TEXTURE_SIZE,
				.m_Height = SMALL_TEXTURE_SIZE,
				.m_Format = render::TextureFormat::RGBA8,
				.m_Type = render::TextureType::TEXTURE_CUBE,
				.m_IsSampledOnly = true,
			}
		);

		if (core::IsNullHandle(flat) || core::IsNullHandle(cube) || !render::BeginFrame(device))
		{
			Check(false, "textures created and frame begun");
			render::DestroyTexture(device, flat);
			render::DestroyTexture(device, cube);

			return;
		}

		constexpr u32 SIZE = SMALL_TEXTURE_SIZE;
		// Room for a level twice as wide, so only the level itself is wrong.
		const std::vector<u8> pixels(static_cast<size_t>(SIZE) * SIZE * 4 * 2, 0);
		const u32 bytes = static_cast<u32>(pixels.size());
		const size_t queuedCount = device.m_PendingCopies.size();
		Check
		(
			!render::UploadToTextureLevel(device, flat, pixels.data(), SIZE * SIZE * 4 - 1, SIZE, SIZE, 0, 0),
			"a level with one byte missing is refused"
		);

		Check
		(
			!render::UploadToTextureLevel(device, flat, pixels.data(), bytes, SIZE * 2, SIZE, 0, 0),
			"a level wider than the texture is refused"
		);

		Check
		(
			!render::UploadToTextureLevel(device, flat, pixels.data(), bytes, SIZE / 2, SIZE / 2, 1, 0),
			"a mip the texture does not have is refused"
		);

		Check
		(
			!render::UploadToTextureLevel(device, flat, pixels.data(), bytes, SIZE, SIZE, 0, 1),
			"a second layer of a flat texture is refused"
		);

		Check
		(
			!render::UploadToTextureLevel(device, cube, pixels.data(), bytes, SIZE, SIZE, 0, render::CUBE_FACE_COUNT),
			"a seventh cube face is refused"
		);

		Check(device.m_PendingCopies.size() == queuedCount, "no copy was queued");
		Check(render::EndFrame(device, {}, nullptr), "the frame completes");
		render::DestroyTexture(device, flat);
		render::DestroyTexture(device, cube);
	}

	void TestRangesPastTheBufferEnd(render::Device& device)
	{
		std::printf("uploads and readbacks past the end of a buffer\n");
		constexpr u32 BUFFER_BYTES = 256;
		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "UploadTestRange",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);

		if (!render::BeginFrame(device))
		{
			Check(false, "frame begun");

			return;
		}

		std::vector<u8> bytes(BUFFER_BYTES * 4, 0x5a);
		Check
		(
			!render::UploadToBuffer(device, buffer, 0, bytes.data(), BUFFER_BYTES * 4),
			"an upload larger than the buffer is refused"
		);

		Check
		(
			!render::UploadToBuffer(device, buffer, BUFFER_BYTES - 4, bytes.data(), 8),
			"an upload that ends past the buffer is refused"
		);

		Check(render::BeginUploadToBuffer(device, buffer, 0xfffffff0u, 0x20) == nullptr, "offset + size does not wrap around");

		Check
		(
			render::UploadToBuffer(device, buffer, 0, bytes.data(), BUFFER_BYTES),
			"an upload of the whole buffer is accepted"
		);

		std::vector<u8> tooBig(1, 0x77);
		render::QueueBufferReadback(device, buffer, BUFFER_BYTES * 16, &tooBig);
		std::vector<u8> whole;
		render::QueueBufferReadback(device, buffer, BUFFER_BYTES, &whole);
		Check(render::EndFrame(device, {}, nullptr), "the frame completes");
		Check(tooBig.size() == 1 && tooBig[0] == 0x77, "the oversized readback left its destination alone");

		Check(whole.size() == BUFFER_BYTES, "a readback of the whole buffer still runs");
		render::DestroyBuffer(device, buffer);
	}

	// A readback the frame cannot deliver makes EndFrame return false and leaves its destination empty.
	void TestReadbacksThatCannotBeDelivered(render::Device& device)
	{
		std::printf("readbacks that cannot be delivered\n");
		constexpr u32 BUFFER_BYTES = 256;
		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "UploadTestGoneBuffer",
				.m_Size = BUFFER_BYTES,
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);

		std::vector<u8> bytes(BUFFER_BYTES, 0x77);

		if (!render::BeginFrame(device))
		{
			Check(false, "frame begun");

			return;
		}

		render::QueueBufferReadback(device, buffer, BUFFER_BYTES, &bytes);
		render::DestroyBuffer(device, buffer);
		Check(!render::EndFrame(device, {}, nullptr), "a frame whose readback source was destroyed returns false");

		Check(bytes.empty(), "that readback's destination is empty");

		const render::TextureHandle texture = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "UploadTestGoneTexture",
				.m_Width = 4,
				.m_Height = 4,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);

		render::DestroyTexture(device, texture);
		std::vector<u8> pixels(4, 0x77);

		if (!render::BeginFrame(device))
		{
			Check(false, "second frame begun");

			return;
		}

		Check(!render::EndFrame(device, texture, &pixels), "a refused colour readback makes EndFrame return false");

		Check(pixels.empty(), "the colour destination is empty");
		Check(render::BeginFrame(device) && render::EndFrame(device, {}, nullptr), "the next frame completes");
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("uploads on %s\n", render::GetBackendName(device));
	TestStaleDestinations(device);
	TestRangesPastTheBufferEnd(device);
	TestReadbacksThatCannotBeDelivered(device);
	TestLevelsTheTextureDoesNotHave(device);
	TestHalfFloatTarget(device);
	TestBlockCompressedMips(device);
	TestManyRingRecycles(device);
	TestLargeMipChain(device);
	render::DestroyDevice(device);

	const int exitCode = render::gputest::FinishTest(g_FailureCount);

	// a pass that left the BC7 section out is a skip in CTest, not a full pass
	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");

		return EXIT_SKIPPED;
	}

	return exitCode;
}
