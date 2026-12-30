// Source/Render/GLTFMeshopt.cpp

#include "GLTFMeshopt.h"

#include <cstring>

#include "cgltf/cgltf.h"
#include "meshoptimizer.h"

#include "Core/Array.h"

namespace
{
	// True for a view this importer has to decode: compressed, with the compressed bytes loaded and no uncompressed ones.
	bool IsDecodeNeeded(const cgltf_buffer_view& view)
	{
		return view.has_meshopt_compression &&
			view.data == nullptr &&
			view.buffer->data == nullptr &&
			view.meshopt_compression.buffer->data != nullptr;
	}

	// The compressed bytes lie inside their buffer and the view's size is count * stride. cgltf_validate tests the same with
	// sums and products that can wrap, and lets a stride of 0 through, which the decoders do not accept.
	bool IsViewConsistent(const cgltf_buffer_view& view)
	{
		const cgltf_meshopt_compression& compression = view.meshopt_compression;
		const cgltf_size totalBytes = compression.buffer->size;

		return compression.offset <= totalBytes &&
			compression.size <= totalBytes - compression.offset &&
			compression.stride != 0 &&
			compression.count != 0 &&
			view.size % compression.stride == 0 &&
			view.size / compression.stride == compression.count;
	}

	// Decodes one view into view.data (view.size bytes) and undoes its filter; false when meshoptimizer refuses the stream.
	bool DecodeView(cgltf_buffer_view& view)
	{
		const cgltf_meshopt_compression& compression = view.meshopt_compression;
		const u8* source = static_cast<const u8*>(compression.buffer->data) + compression.offset;
		using Decoder = int (*)(void*, size_t, size_t, const u8*, size_t);
		Decoder decode = nullptr;

		switch (compression.mode)
		{
			case cgltf_meshopt_compression_mode_attributes: decode = meshopt_decodeVertexBuffer; break;
			case cgltf_meshopt_compression_mode_triangles: decode = meshopt_decodeIndexBuffer; break;
			case cgltf_meshopt_compression_mode_indices: decode = meshopt_decodeIndexSequence; break;
			default: return false;
		}

		if (decode(view.data, compression.count, compression.stride, source, compression.size) != 0)
		{
			return false;
		}

		// cgltf_validate allows a filter on the attributes mode only.
		if (compression.filter == cgltf_meshopt_compression_filter_octahedral)
		{
			meshopt_decodeFilterOct(view.data, compression.count, compression.stride);
		}
		else if (compression.filter == cgltf_meshopt_compression_filter_quaternion)
		{
			meshopt_decodeFilterQuat(view.data, compression.count, compression.stride);
		}
		else if (compression.filter == cgltf_meshopt_compression_filter_exponential)
		{
			meshopt_decodeFilterExp(view.data, compression.count, compression.stride);
		}

		return true;
	}

	// cgltf_validate checks sparse indices only where a buffer holds them, and cgltf_accessor_unpack_floats writes at each
	// index without a check, so the indices in decoded views are tested here. Their ranges inside the views were checked.
	bool IsEverySparseIndexInRange(const cgltf_accessor& accessor)
	{
		const cgltf_accessor_sparse& sparse = accessor.sparse;
		const cgltf_size indexBytes = cgltf_component_size(sparse.indices_component_type);
		const u8* indices = static_cast<const u8*>(sparse.indices_buffer_view->data) +
			sparse.indices_byte_offset;

		for (cgltf_size k = 0; k < sparse.count; ++k)
		{
			u32 index = 0; // glTF data is little-endian, as every target of this project is
			std::memcpy(&index, indices + k * indexBytes, indexBytes);

			if (index >= accessor.count)
			{
				return false;
			}
		}

		return true;
	}

	bool IsEveryDecodedSparseIndexInRange(const cgltf_data& gltf)
	{
		for (cgltf_size i = 0; i < gltf.accessors_count; ++i)
		{
			const cgltf_accessor& accessor = gltf.accessors[i];

			if (!accessor.is_sparse || accessor.sparse.indices_buffer_view->data == nullptr)
			{
				continue;
			}

			const bool isInRange = IsEverySparseIndexInRange(accessor);

			if (!isInRange)
			{
				return false;
			}
		}

		return true;
	}
} // namespace

namespace render
{
	const char* MeshoptDecodeStatusText(MeshoptDecodeStatus status)
	{
		switch (status)
		{
			case MeshoptDecodeStatus::OK: return "no error";
			case MeshoptDecodeStatus::INVALID_VIEW: return "a compressed buffer view has a range or size that does not fit";
			case MeshoptDecodeStatus::TOO_LARGE:
				return "the compressed buffer views decode to more bytes than the importer accepts";
			case MeshoptDecodeStatus::OUT_OF_MEMORY: return "out of memory";
			case MeshoptDecodeStatus::CORRUPT_STREAM: return "a compressed stream is damaged or of an unknown version";
			case MeshoptDecodeStatus::SPARSE_INDEX_OUT_OF_RANGE: return "a sparse accessor has an index outside the accessor";
		}

		return "unknown error";
	}

	MeshoptDecodeStatus DecodeMeshoptViews(cgltf_data& gltf, core::Allocator allocator, jobs::JobSystem* jobSystem)
	{
		core::Array<cgltf_buffer_view*> views(allocator);
		u64 decodedBytes = 0;

		for (cgltf_size i = 0; i < gltf.buffer_views_count; ++i)
		{
			cgltf_buffer_view& view = gltf.buffer_views[i];

			if (!IsDecodeNeeded(view))
			{
				continue;
			}

			if (!IsViewConsistent(view))
			{
				return MeshoptDecodeStatus::INVALID_VIEW;
			}

			if (view.size > MAX_MESHOPT_DECODED_BYTES - decodedBytes)
			{
				return MeshoptDecodeStatus::TOO_LARGE;
			}

			decodedBytes += view.size;

			if (!core::Push(views, &view))
			{
				return MeshoptDecodeStatus::OUT_OF_MEMORY;
			}
		}

		core::Array<u8> isDecoded(allocator);

		if (!core::SetCount(isDecoded, views.m_Count, u8{ 0 }))
		{
			return MeshoptDecodeStatus::OUT_OF_MEMORY;
		}

		// All memory is taken here, on one thread; the jobs only decode.
		for (cgltf_buffer_view* view : views)
		{
			view->data = gltf.memory.alloc_func(gltf.memory.user_data, view->size);

			if (view->data == nullptr)
			{
				return MeshoptDecodeStatus::OUT_OF_MEMORY;
			}
		}

		const auto decodeRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end; ++i)
			{
				isDecoded[i] = DecodeView(*views[i]) ? 1 : 0;
			}
		};

		jobs::ParallelFor(jobSystem, "gltf meshopt decode", static_cast<u32>(views.m_Count), 1, decodeRange);

		for (const u8 ok : isDecoded)
		{
			if (ok == 0)
			{
				return MeshoptDecodeStatus::CORRUPT_STREAM;
			}
		}

		if (!IsEveryDecodedSparseIndexInRange(gltf))
		{
			return MeshoptDecodeStatus::SPARSE_INDEX_OUT_OF_RANGE;
		}

		return MeshoptDecodeStatus::OK;
	}
} // namespace render
