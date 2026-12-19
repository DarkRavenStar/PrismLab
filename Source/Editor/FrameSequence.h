// Source/Editor/FrameSequence.h
// The numbered PNG sequence of `--tour-frames` and `--selftest-frames`, written in parallel: the frame loop reads the picture
// back (it must, on the thread that owns the renderer) and hands it over; a job of the job system converts it, encodes the
// PNG once and writes it to every numbered file it fills (a self-test frame repeats to fit the video). A fixed ring of
// slots bounds the memory: when every slot is busy the frame loop waits for the oldest one.
// Before: one SDL_SavePNG per numbered file on the frame loop, about 7.4 files a second at 1920x1080 (from the PC
// end-to-end pass, 2026-12-13), so a full self-test recording ran past 900 s.

#pragma once

#include <memory>
#include <string>

#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"

struct SDL_Renderer;
struct SDL_Surface;

namespace editor
{
	// One picture on its way to disk: the read-back pixels, where they go, and the job's result.
	struct FrameSequenceSlot
	{
		SDL_Surface* m_Pixels = nullptr; // owned until the job ends; freed by the job
		std::string m_Prefix; // file name before the six-digit number
		u32 m_FirstNumber = 0; // the first file is <prefix><first number>.png
		// files with the same picture: first number .. first number + count - 1
		u32 m_CopyCount = 0;
		bool m_HasFailed = false; // written by the job, read after its counter is done
		jobs::Counter m_Counter;
	};

	struct FrameSequenceWriter
	{
		// null: every picture is written on the caller, as before
		jobs::JobSystem* m_Jobs = nullptr;
		std::unique_ptr<FrameSequenceSlot[]> m_Slots;
		u32 m_SlotCount = 0;
		u32 m_NextSlot = 0; // the ring's next slot (the oldest in flight when all are busy)
		u32 m_WrittenFileCount = 0; // files of finished slots
		u32 m_PictureCount = 0; // pictures queued (each encoded once)
		// time the caller spent in QueueSequenceFrame (read-back, waiting for a free slot), in SDL performance counter ticks
		u64 m_CallerTicks = 0;
		// the part of m_CallerTicks spent waiting for the oldest slot's job (encoding is the bottleneck when it is large)
		u64 m_WaitTicks = 0;
		bool m_HasFailed = false; // a finished slot failed (sticky)
	};

	// At most this many pictures in flight (8 MiB each at 1920x1080 RGBA): enough to keep every worker of a desktop busy.
	inline constexpr u32 MAX_FRAME_SEQUENCE_SLOTS = 16;

	// Sets up the ring: two slots per worker (one encoding, one waiting), at least one, at most MAX_FRAME_SEQUENCE_SLOTS.
	void InitializeFrameSequenceWriter(FrameSequenceWriter& writer, jobs::JobSystem* jobs);

	// Takes ownership of `pixels` (any SDL pixel format; the alpha channel is dropped, as in a screenshot) and queues
	// <prefix>NNNNNN.png for NNNNNN = firstNumber .. firstNumber + copyCount - 1. False when an earlier picture failed to
	// be written (the run should stop); `pixels` is freed either way.
	bool QueueSequenceSurface
	(
		FrameSequenceWriter& writer,
		SDL_Surface* pixels,
		const std::string& prefix,
		u32 firstNumber,
		u32 copyCount
	);

	// Reads back the renderer's current target and queues it (QueueSequenceSurface). False when the read-back or an earlier
	// write failed.
	bool QueueSequenceFrame
	(
		FrameSequenceWriter& writer,
		SDL_Renderer* renderer,
		const std::string& prefix,
		u32 firstNumber,
		u32 copyCount
	);

	// Waits for every picture in flight and frees the ring. True when every file was written.
	bool FinishFrameSequence(FrameSequenceWriter& writer);
} // namespace editor
