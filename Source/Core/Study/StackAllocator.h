// Source/Core/Study/StackAllocator.h
// StackAllocator: one block used from both ends (a double-ended stack). Typical split: persistent data (level, asset
// tables) grows up from the front and is rewound when the level unloads; temporaries grow down from the back and are
// rewound every frame or task. The two ends fail cleanly (nullptr) when they would meet.
// USAGE:
//   core::StackAllocator stack = core::CreateStackAllocator(64 << 20, core::HeapAllocator());
//   core::Allocator persistent = core::StackFrontAllocator(stack);
//   core::Allocator temporary = core::StackBackAllocator(stack);
//   const core::StackMark mark = core::GetStackMark(stack, core::StackEnd::BACK);  /* temporaries */  core::RewindStack(stack, mark);
//   core::DestroyStackAllocator(stack);

#pragma once

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	enum class StackEnd : u8
	{
		FRONT, // grows from m_Base upwards
		BACK, // grows from m_Base + m_Capacity downwards
	};

	// The most recent back-end blocks are remembered so that freeing the newest one also gives back the alignment
	// padding that allocating it left above it (the back grows down, so the padding sits between two blocks).
	inline constexpr u32 STACK_BACK_BLOCK_HISTORY = 16;

	struct StackBackBlock
	{
		u64 m_Start = 0; // offset of the block from m_Base
		// m_BackSize before the block was allocated: what a free restores
		u64 m_PreviousBackSize = 0;
	};

	struct StackAllocator
	{
		u8* m_Base = nullptr;
		u64 m_Capacity = 0;
		u64 m_FrontSize = 0; // bytes used at the front: [m_Base, m_Base + m_FrontSize)
		// bytes used at the back: [m_Base + m_Capacity - m_BackSize, m_Base + m_Capacity)
		u64 m_BackSize = 0;
		u64 m_PeakSize = 0; // highest m_FrontSize + m_BackSize seen
		StackBackBlock m_BackBlocks[STACK_BACK_BLOCK_HISTORY]; // newest back blocks, oldest first
		u32 m_BackBlockCount = 0;
		// where m_Base came from; m_Functions == nullptr when the caller owns the buffer
		Allocator m_Backing{};
	};

	struct StackMark
	{
		StackEnd m_End = StackEnd::FRONT;
		u64 m_Size = 0;
	};

	// Takes `capacity` bytes from `backing`. Empty stack (m_Base == nullptr) when that fails.
	[[nodiscard]] StackAllocator CreateStackAllocator(u64 capacity, Allocator backing);

	// The caller retains ownership of the buffer and must keep it alive until the stack is no longer used.
	[[nodiscard]] StackAllocator CreateStackAllocatorFromBuffer(void* memory, u64 size);

	void DestroyStackAllocator(StackAllocator& stack);

	// Not zeroed. nullptr when the two ends would overlap.
	[[nodiscard]] void* AllocateFromStack(StackAllocator& stack, StackEnd end, u64 size, u64 alignment = MALLOC_ALIGNMENT);

	inline StackMark GetStackMark(const StackAllocator& stack, StackEnd end)
	{
		return StackMark
		{
			.m_End = end,
			.m_Size = end == StackEnd::FRONT ? stack.m_FrontSize : stack.m_BackSize,
		};
	}

	// The mark size must not exceed the current size of its end; later allocations on that end become invalid.
	void RewindStack(StackAllocator& stack, StackMark mark);

	inline u64 GetStackFreeSize(const StackAllocator& stack)
	{
		return stack.m_Capacity - stack.m_FrontSize - stack.m_BackSize;
	}

	// Allocator views borrow the stack. Front frees and resizes reclaim space only for the most recent block.
	// Back frees reclaim only the most recent block with a history record; back resizes only shrink and reclaim nothing.
	Allocator StackFrontAllocator(StackAllocator& stack);

	Allocator StackBackAllocator(StackAllocator& stack);
} // namespace core
