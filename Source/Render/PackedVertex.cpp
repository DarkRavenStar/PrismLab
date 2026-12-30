// Source/Render/PackedVertex.cpp
// Packing of the model viewer's vertex; see PackedVertex.h.

#include "PackedVertex.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "PBRConstants.h"

#include "Core/HalfFloat.h"

namespace
{
	constexpr f32 LARGEST_HALF = 65504.0f; // a larger value would become infinity
	constexpr f32 MIN_TANGENT_LENGTH_SQUARED = 0.25f;

	// The point of the square [-1, 1]^2 that stands for `direction` (PackedVertex.h, EncodeOctahedral).
	void ProjectOntoOctahedron(core::Vec3 direction, f32 (&point)[2])
	{
		point[0] = 0.0f;
		point[1] = 0.0f;
		const f32 norm = std::fabs(direction.x) + std::fabs(direction.y) + std::fabs(direction.z);

		const bool isNormFinite = std::isfinite(norm);

		if (!(norm > 0.0f) || !isNormFinite)
		{
			return;
		}

		const f32 x = direction.x / norm;
		const f32 y = direction.y / norm;

		if (direction.z >= 0.0f)
		{
			point[0] = x;
			point[1] = y;

			return;
		}

		point[0] = (1.0f - std::fabs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
		point[1] = (1.0f - std::fabs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
	}

	// The signed 16-bit code nearest to a value of -1 to 1.
	i16 ToSnorm16(f32 value)
	{
		return static_cast<i16>(std::lround(std::clamp(value, -1.0f, 1.0f) * render::SNORM16_MAX));
	}

	// The same among the codes whose lowest bit is as asked: less than one step from the value.
	i16 ToSnorm16WithLowestBit(f32 value, bool isLowestBitSet)
	{
		const f32 scaled = std::clamp(value, -1.0f, 1.0f) * render::SNORM16_MAX;
		i32 code = static_cast<i32>(std::lround(scaled));

		if (((code & 1) != 0) != isLowestBitSet)
		{
			code += scaled >= static_cast<f32>(code) ? 1 : -1;

			// Past an end of the range: the neighbour on the other side has the same lowest bit.
			if (code > render::SNORM16_MAX)
			{
				code -= 2;
			}
			else if (code < -render::SNORM16_MAX)
			{
				code += 2;
			}
		}

		return static_cast<i16>(code);
	}

	// How far a coordinate is from its half float (round to nearest). A half float has 10 fraction bits, so a value in
	// [2^(e-1), 2^e) sits on a grid of 2^(e-11); the grid stops shrinking below 2^-14 (denormals).
	f32 HalfError(f32 value)
	{
		constexpr i32 SMALLEST_EXPONENT = -13;
		constexpr i32 FRACTION_BITS_BELOW_EXPONENT = 11;
		int exponent = 0;
		const f32 magnitude = std::fabs(value);

		// PackUV clamps to the largest half: a coordinate past it is off by the excess (infinity stays infinite).
		if (magnitude > LARGEST_HALF)
		{
			return magnitude - LARGEST_HALF;
		}

		std::frexp(magnitude, &exponent);
		const f32 step = std::ldexp(1.0f, std::max(exponent, SMALLEST_EXPONENT) - FRACTION_BITS_BELOW_EXPONENT);

		return std::fabs(magnitude - std::nearbyint(magnitude / step) * step);
	}

	void PackUV(const f32* uv, u16 (&packed)[2])
	{
		for (u32 axis = 0; axis < 2; ++axis)
		{
			// std::clamp returns a NaN unchanged, and a half made from it is arbitrary: a NaN coordinate becomes 0
			const f32 coordinate = std::isnan(uv[axis]) ? 0.0f : uv[axis];
			packed[axis] = core::FloatToHalf(std::clamp(coordinate, -LARGEST_HALF, LARGEST_HALF));
		}
	}
} // namespace

namespace render
{
	void EncodeOctahedral(core::Vec3 direction, i16 (&code)[2])
	{
		f32 point[2];
		ProjectOntoOctahedron(direction, point);
		code[0] = ToSnorm16(point[0]);
		code[1] = ToSnorm16(point[1]);
	}

	core::Vec3 DecodeOctahedral(const i16 (&code)[2])
	{
		const f32 x = std::max(static_cast<f32>(code[0]) / SNORM16_MAX, -1.0f);
		const f32 y = std::max(static_cast<f32>(code[1]) / SNORM16_MAX, -1.0f);
		core::Vec3 direction =
		{
			.x = x,
			.y = y,
			.z = 1.0f - std::fabs(x) - std::fabs(y),
		};

		const f32 fold = std::clamp(-direction.z, 0.0f, 1.0f);
		direction.x += direction.x >= 0.0f ? -fold : fold;
		direction.y += direction.y >= 0.0f ? -fold : fold;

		return Normalize(direction);
	}

	PackedVertex PackVertex(const Vertex& vertex, const f32* secondUv, const f32* tangent)
	{
		PackedVertex packed;
		std::memcpy(packed.m_Position, vertex.m_Position, sizeof packed.m_Position);
		EncodeOctahedral
		(
			{
				.x = vertex.m_Normal[0],
				.y = vertex.m_Normal[1],
				.z = vertex.m_Normal[2],
			},
			packed.m_Normal
		);

		PackUV(vertex.m_Uv, packed.m_Uv0);

		if (secondUv != nullptr)
		{
			PackUV(secondUv, packed.m_Uv1);
		}

		if (tangent == nullptr)
		{
			return packed;
		}

		const core::Vec3 direction =
		{
			.x = tangent[0],
			.y = tangent[1],
			.z = tangent[2],
		};

		if (!(Dot(direction, direction) > MIN_TANGENT_LENGTH_SQUARED))
		{
			return packed;
		}

		f32 point[2];
		ProjectOntoOctahedron(direction, point);
		packed.m_Tangent[0] = ToSnorm16(point[0]);
		packed.m_Tangent[1] = ToSnorm16WithLowestBit(point[1], tangent[3] < 0.0f);

		// The code that means "no tangent" is a corner of the square. All four corners stand for the same direction (0, 0, -1),
		// so a tangent that lands on it takes the neighbouring corner, which keeps the second value and with it the sign.
		if (packed.m_Tangent[0] == PACKED_NO_TANGENT && packed.m_Tangent[1] == PACKED_NO_TANGENT)
		{
			packed.m_Tangent[0] = SNORM16_MAX;
		}

		return packed;
	}

	bool PackModelVertices(const ModelAsset& model, core::Array<PackedVertex>& packedVertices, core::Array<u32>& baseVertices)
	{
		u64 vertexCount = 0;

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			vertexCount += primitive.m_Mesh.m_Vertices.size();
		}

		// cleared first: a failed reserve below must not leave the rows of the last model for a caller that ignores the result
		core::Clear(packedVertices);
		core::Clear(baseVertices);
		const bool hasPackedVertices = core::Reserve(packedVertices, vertexCount);

		if (!hasPackedVertices)
		{
			return false;
		}

		const bool hasBaseVertices = core::Reserve(baseVertices, model.m_Primitives.size());

		if (!hasBaseVertices)
		{
			return false;
		}

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			const std::vector<Vertex>& vertices = primitive.m_Mesh.m_Vertices;
			const bool hasSecondUv = primitive.m_SecondUv.size() == vertices.size() * MODEL_SECOND_UV_FLOATS;
			const bool hasTangents = primitive.m_Tangents.size() == vertices.size() * MODEL_TANGENT_FLOATS;
			core::PushReserved(baseVertices, static_cast<u32>(packedVertices.m_Count));

			for (size_t vertex = 0; vertex < vertices.size(); ++vertex)
			{
				core::PushReserved
				(
					packedVertices,
					PackVertex
					(
						vertices[vertex],
						hasSecondUv
							? primitive.m_SecondUv.data() + vertex * MODEL_SECOND_UV_FLOATS
							: nullptr,
						hasTangents
							? primitive.m_Tangents.data() + vertex * MODEL_TANGENT_FLOATS
							: nullptr
					)
				);
			}
		}

		return true;
	}

	// How much the texture transforms (KHR_texture_transform) of a primitive's material enlarge a distance between two texture
	// coordinates; at least 1.
	static f32 LargestUVScale(const ModelAsset& model, const ModelPrimitive& primitive)
	{
		f32 largestScale = 1.0f;

		if (primitive.m_Material >= model.m_Materials.size())
		{
			return largestScale;
		}

		for (u32 i = 0; i < PBR_TEXTURE_SLOT_COUNT; ++i)
		{
			const ModelTextureSlot& slot = PBRSlotOf(model.m_Materials[primitive.m_Material], i);

			if (slot.m_Image == NO_MODEL_INDEX)
			{
				continue;
			}

			f32 matrix[6];
			TextureTransformMatrix(slot, matrix);
			const f32 scaleU = std::fabs(matrix[0]) + std::fabs(matrix[1]);
			const f32 scaleV = std::fabs(matrix[3]) + std::fabs(matrix[4]);
			largestScale = std::max(largestScale, std::max(scaleU, scaleV));
		}

		return largestScale;
	}

	f32 WorstHalfUVErrorInTexels(const ModelAsset& model)
	{
		f32 largestEdge = 0.0f;

		for (const ModelImage& image : model.m_Images)
		{
			largestEdge = std::max(largestEdge, static_cast<f32>(std::max(image.m_Width, image.m_Height)));
		}

		f32 worstError = 0.0f;

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			const std::vector<Vertex>& vertices = primitive.m_Mesh.m_Vertices;
			f32 worstOfPrimitive = 0.0f;

			for (const Vertex& vertex : vertices)
			{
				worstOfPrimitive = std::max({ worstOfPrimitive, HalfError(vertex.m_Uv[0]), HalfError(vertex.m_Uv[1]) });
			}

			// PackModelVertices packs the second set only when it has two floats per vertex.
			const bool hasSecondUv = primitive.m_SecondUv.size() == vertices.size() * MODEL_SECOND_UV_FLOATS;

			const size_t secondUvCount = hasSecondUv ? primitive.m_SecondUv.size() : 0;

			for (size_t i = 0; i < secondUvCount; ++i)
			{
				worstOfPrimitive = std::max(worstOfPrimitive, HalfError(primitive.m_SecondUv[i]));
			}

			worstError = std::max(worstError, worstOfPrimitive * LargestUVScale(model, primitive));
		}

		return worstError * largestEdge;
	}

	PackedModelVertices PackModelVertices(const ModelAsset& model)
	{
		PackedModelVertices packed;
		size_t vertexCount = 0;

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			const std::vector<Vertex>& vertices = primitive.m_Mesh.m_Vertices;
			vertexCount += vertices.size();
		}

		packed.m_Vertices.reserve(vertexCount);
		packed.m_BaseVertices.reserve(model.m_Primitives.size());

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			const std::vector<Vertex>& vertices = primitive.m_Mesh.m_Vertices;
			const bool hasSecondUv = primitive.m_SecondUv.size() == vertices.size() * MODEL_SECOND_UV_FLOATS;
			const bool hasTangents = primitive.m_Tangents.size() == vertices.size() * MODEL_TANGENT_FLOATS;
			packed.m_BaseVertices.push_back(static_cast<u32>(packed.m_Vertices.size()));

			for (size_t v = 0; v < vertices.size(); ++v)
			{
				packed.m_Vertices.push_back(PackVertex
				(
					vertices[v],
					hasSecondUv
						? primitive.m_SecondUv.data() + v * MODEL_SECOND_UV_FLOATS
						: nullptr,
					hasTangents ? primitive.m_Tangents.data() + v * MODEL_TANGENT_FLOATS : nullptr
				));
			}
		}

		return packed;
	}
} // namespace render
