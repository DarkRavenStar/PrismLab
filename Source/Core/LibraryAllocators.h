// Source/Core/LibraryAllocators.h
// Adaptors that let third-party libraries allocate from one of our Allocators through their callbacks.
//
// Memory:
//   - Most library callbacks free without a size, so these keep a 16-byte header before each block.
//     See AllocateUnsized and friends.
//   - Our own code passes sizes and never needs it.
//   - The adaptor (and the allocator behind it) must outlive every block the library still holds.
//
// USAGE (the library's callbacks receive &adaptor as their user pointer):
//   core::LibraryAllocator adaptor{ .m_Allocator = core::HeapAllocator() };   // must be thread-safe if the library
//                                                                              // allocates from several threads
//   cgltf_options options{};  options.memory = { core::CgltfAllocate, core::CgltfFree, &adaptor };
//   ImGui::SetAllocatorFunctions(core::ImGuiAllocate, core::ImGuiFree, &adaptor);
//   stream.zalloc = core::MinizAllocate;  stream.zfree = core::MinizFree;  stream.opaque = &adaptor;
//   Vulkan / VMA: Core/VulkanAllocationCallbacks.h (header-only, needs the Vulkan headers).
//
// Other libraries:
//   - stb_truetype takes the adaptor in stbtt_fontinfo::userdata (STBTT_malloc(size, user) -> CallbackMalloc(user, size)).
//   - stb_image has only compile-time macros, so Source/Render/ImageDecode.cpp points a thread-local at the adaptor around
//     each decode.
//   - libktx, basis_universal, astcenc (no runtime allocation callbacks) and SDL (only the global SDL_SetMemoryFunctions)
//     cannot take a per-call allocator; feed them caller-owned buffers where their API allows.

#pragma once

#include <cstddef>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	// ---- Blocks that remember their own size and alignment (for callbacks without a size on free or realloc).

	// nullptr when out of memory. The block is aligned to max(alignment, 16).
	[[nodiscard]] void* AllocateUnsized(Allocator allocator, u64 size, u64 alignment = MALLOC_ALIGNMENT);

	// A null memory pointer allocates, including for zero size; otherwise zero size frees and returns nullptr.
	// On failure memory stays valid. The alignment must match the block's original alignment.
	[[nodiscard]] void* ReallocateUnsized(Allocator allocator, void* memory, u64 newSize, u64 alignment = MALLOC_ALIGNMENT);

	void FreeUnsized(Allocator allocator, void* memory); // nullptr is ignored

	// Returns 0 for nullptr; otherwise memory must be an unsized allocation.
	u64 GetUnsizedAllocationSize(const void* memory);

	// The user pointer every callback below receives.
	struct LibraryAllocator
	{
		Allocator m_Allocator{}; // set by the owner; null until then
	};

	// cgltf (cgltf_options::memory): void* (*)(void* user, cgltf_size size), void (*)(void* user, void* ptr).
	void* CgltfAllocate(void* user, size_t size);

	void CgltfFree(void* user, void* memory);

	// Dear ImGui (ImGui::SetAllocatorFunctions): ImGuiMemAllocFunc, ImGuiMemFreeFunc.
	void* ImGuiAllocate(size_t size, void* user);

	void ImGuiFree(void* memory, void* user);

	// miniz (mz_stream zalloc / zfree, tdefl / tinfl): mz_alloc_func, mz_free_func, mz_realloc_func.
	void* MinizAllocate(void* user, size_t itemCount, size_t itemSize);

	void MinizFree(void* user, void* memory);

	// Returns nullptr on size overflow or allocation failure, leaving the original block valid.
	void* MinizReallocate(void* user, void* memory, size_t itemCount, size_t itemSize);

	// malloc / realloc / free shapes with a user pointer first (many C libraries).
	void* CallbackMalloc(void* user, size_t size);

	void* CallbackAlignedMalloc(void* user, size_t size, size_t alignment);

	void* CallbackRealloc(void* user, void* memory, size_t size);

	void* CallbackAlignedRealloc(void* user, void* memory, size_t size, size_t alignment);

	void CallbackFree(void* user, void* memory);
} // namespace core
