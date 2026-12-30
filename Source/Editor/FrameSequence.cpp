// Source/Editor/FrameSequence.cpp
// See FrameSequence.h. The PNG is SDL's own writer (SDL_SavePNG_IO), encoded once per picture into memory and written to
// each of its numbered files, on a job.

#include "Editor/FrameSequence.h"

#include <algorithm>
#include <cstdio>

#include "SDL3/SDL.h"

#include "Core/Log.h"
#include "Platform/FileWrite.h"

namespace
{
	constexpr u32 SLOTS_PER_WORKER = 2; // one picture encoding, one read back and waiting
	constexpr u32 FRAME_NUMBER_TEXT_SIZE = 32;

	std::string SequenceFilePath(const std::string& prefix, u32 number)
	{
		char frameNumber[FRAME_NUMBER_TEXT_SIZE];
		std::snprintf(frameNumber, sizeof(frameNumber), "%06u.png", number);

		return prefix + frameNumber;
	}

	// The whole file or nothing: a failed write leaves the file that was there.
	bool WriteFileBytes(const std::string& path, const void* bytes, size_t size)
	{
		const std::span<const u8> content(static_cast<const u8*>(bytes), size);
		const platform::PlatformStatus status =
			platform::WriteFileAtomically(path.c_str(), content, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		if (status != platform::PlatformStatus::OK)
		{
			CORE_LOG_ERROR("frame sequence: %s not written: %s", path.c_str(), platform::GetPlatformStatusName(status));
		}

		return status == platform::PlatformStatus::OK;
	}

	// The job: drop the alpha (RGB24, as SaveScreenshot), encode the PNG once into memory, write every numbered copy.
	bool EncodeAndWrite(editor::FrameSequenceSlot& slot)
	{
		SDL_Surface* rgb = SDL_ConvertSurface(slot.m_Pixels, SDL_PIXELFORMAT_RGB24);
		SDL_DestroySurface(slot.m_Pixels);
		slot.m_Pixels = nullptr;

		if (rgb == nullptr)
		{
			CORE_LOG_ERROR("frame sequence: surface conversion failed: %s", SDL_GetError());

			return false;
		}

		SDL_IOStream* memory = SDL_IOFromDynamicMem();
		bool isOk = memory != nullptr;

		if (isOk)
		{
			isOk = SDL_SavePNG_IO(rgb, memory, false);
		}

		SDL_DestroySurface(rgb);

		if (!isOk)
		{
			CORE_LOG_ERROR("frame sequence: PNG encoding failed: %s", SDL_GetError());
		}

		const void* bytes = isOk
			? SDL_GetPointerProperty(SDL_GetIOProperties(memory), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, nullptr)
			: nullptr;
		const Sint64 size = isOk ? SDL_TellIO(memory) : -1;

		for (u32 copy = 0; isOk && copy < slot.m_CopyCount; ++copy)
		{
			isOk = bytes != nullptr &&
				size > 0 &&
				WriteFileBytes(SequenceFilePath(slot.m_Prefix, slot.m_FirstNumber + copy), bytes, static_cast<size_t>(size));
		}

		if (memory != nullptr)
		{
			SDL_CloseIO(memory);
		}

		return isOk;
	}

	// Waits for the slot's job (if one was queued) and folds its result into the writer.
	void RetireSlot(editor::FrameSequenceWriter& writer, editor::FrameSequenceSlot& slot)
	{
		if (slot.m_CopyCount == 0)
		{
			return;
		}

		if (writer.m_Jobs != nullptr)
		{
			jobs::Wait(*writer.m_Jobs, slot.m_Counter);
		}

		writer.m_HasFailed |= slot.m_HasFailed;
		writer.m_WrittenFileCount += slot.m_HasFailed ? 0 : slot.m_CopyCount;
		slot.m_CopyCount = 0;
		slot.m_HasFailed = false;
	}
} // namespace

namespace editor
{
	void InitializeFrameSequenceWriter(FrameSequenceWriter& writer, jobs::JobSystem* jobs)
	{
		const u32 workerCount = jobs != nullptr ? jobs::WorkerCount(*jobs) : 0;
		writer = FrameSequenceWriter{};
		writer.m_Jobs = workerCount > 0 ? jobs : nullptr;
		writer.m_SlotCount = std::clamp(workerCount * SLOTS_PER_WORKER, 1u, MAX_FRAME_SEQUENCE_SLOTS);

		writer.m_Slots = std::make_unique<FrameSequenceSlot[]>(writer.m_SlotCount);
	}

	bool QueueSequenceSurface
	(
		FrameSequenceWriter& writer,
		SDL_Surface* pixels,
		const std::string& prefix,
		u32 firstNumber,
		u32 copyCount
	)
	{
		if (writer.m_SlotCount == 0)
		{
			const bool hasFailed = writer.m_HasFailed;
			InitializeFrameSequenceWriter(writer, nullptr);
			writer.m_HasFailed = hasFailed;
		}

		FrameSequenceSlot& slot = writer.m_Slots[writer.m_NextSlot];
		writer.m_NextSlot = (writer.m_NextSlot + 1) % writer.m_SlotCount;
		const u64 waitStart = SDL_GetPerformanceCounter();
		RetireSlot(writer, slot);
		writer.m_WaitTicks += SDL_GetPerformanceCounter() - waitStart;

		if (writer.m_HasFailed || copyCount == 0)
		{
			SDL_DestroySurface(pixels);

			return !writer.m_HasFailed;
		}

		++writer.m_PictureCount;
		slot.m_Pixels = pixels;
		slot.m_Prefix = prefix;
		slot.m_FirstNumber = firstNumber;
		slot.m_CopyCount = copyCount;
		FrameSequenceSlot* job = &slot;

		if (writer.m_Jobs == nullptr)
		{
			job->m_HasFailed = !EncodeAndWrite(*job);
			RetireSlot(writer, slot);

			return !writer.m_HasFailed;
		}

		jobs::Submit
		(
			*writer.m_Jobs,
			"frame sequence png",
			&slot.m_Counter,
			[job]
			{
				job->m_HasFailed = !EncodeAndWrite(*job);
			}
		);

		return true;
	}

	bool QueueSequenceFrame
	(
		FrameSequenceWriter& writer,
		SDL_Renderer* renderer,
		const std::string& prefix,
		u32 firstNumber,
		u32 copyCount
	)
	{
		if (renderer == nullptr)
		{
			CORE_LOG_ERROR("frame sequence: capture requires an SDL renderer; native Vulkan capture is unsupported");
			writer.m_HasFailed = true;

			return false;
		}

		const u64 start = SDL_GetPerformanceCounter();
		SDL_Surface* pixels = SDL_RenderReadPixels(renderer, nullptr);

		if (pixels == nullptr)
		{
			CORE_LOG_ERROR("frame sequence: SDL_RenderReadPixels failed: %s", SDL_GetError());
			writer.m_HasFailed = true;

			return false;
		}

		const bool isQueued = QueueSequenceSurface(writer, pixels, prefix, firstNumber, copyCount);
		writer.m_CallerTicks += SDL_GetPerformanceCounter() - start;

		return isQueued;
	}

	bool FinishFrameSequence(FrameSequenceWriter& writer)
	{
		for (u32 i = 0; i < writer.m_SlotCount; ++i)
		{
			RetireSlot(writer, writer.m_Slots[i]);
		}

		const bool isOk = !writer.m_HasFailed;
		writer.m_Slots.reset();
		writer.m_SlotCount = 0;
		writer.m_NextSlot = 0;

		return isOk;
	}
} // namespace editor
