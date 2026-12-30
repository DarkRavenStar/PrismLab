// Source/Render/ModelAsset.cpp

#include "ModelAsset.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

#include "MipFilter.h"

#include "Core/RadixSort.h"
#include "Core/SRGBConversion.h"

namespace
{

	constexpr f32 REPEAT_SPACING_IN_DIAMETERS = 1.1f; // between the copies of RepeatModelInstances

	f32 SquaredDistance(core::Vec3 a, core::Vec3 b)
	{
		const core::Vec3 offset = a - b;

		return Dot(offset, offset);
	}

	// Above this cosine an axis is too close to a direction to build a perpendicular one from.
	constexpr f32 NEARLY_PARALLEL_COSINE = 0.8f;

	// A zero scale leaves nothing of its column of a matrix. Fills those columns of `rotation` (row-major 3 x 3), so that it is
	// a proper rotation which keeps the other columns; with only zero scales it is the identity.
	void FillZeroScaleColumns(const f32 (&scale)[3], f32 (&rotation)[9])
	{
		core::Vec3 columns[3];
		u32 zeroCount = 0;
		u32 zeroColumn = 0;
		u32 knownColumn = 0;

		for (u32 c = 0; c < 3; ++c)
		{
			const bool isZero = scale[c] == 0.0f;
			columns[c].x = rotation[c];
			columns[c].y = rotation[3 + c];
			columns[c].z = rotation[6 + c];
			zeroCount += isZero ? 1u : 0u;
			zeroColumn = isZero ? c : zeroColumn;
			knownColumn = isZero ? knownColumn : c;
		}

		const core::Vec3 axes[3] =
		{
			{
				.x = 1.0f,
				.y = 0.0f,
				.z = 0.0f,
			},
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
			},
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = 1.0f,
			},
		};

		if (zeroCount == 1)
		{
			columns[zeroColumn] = core::Normalize(core::Cross(columns[(zeroColumn + 1) % 3], columns[(zeroColumn + 2) % 3]));
		}
		else if (zeroCount == 2)
		{
			// any turn about the known column is right; this one is the identity when the known column is its own axis
			const core::Vec3 known = columns[knownColumn];
			const u32 next = (knownColumn + 1) % 3;
			const u32 last = (knownColumn + 2) % 3;
			const bool isNextUsable = std::fabs(core::Dot(axes[next], known)) < NEARLY_PARALLEL_COSINE;
			const core::Vec3 axis = isNextUsable ? axes[next] : axes[last];
			columns[next] = core::Normalize(axis - known * core::Dot(axis, known));
			columns[last] = core::Cross(known, columns[next]);
		}
		else if (zeroCount == 3)
		{
			columns[0] = axes[0];
			columns[1] = axes[1];
			columns[2] = axes[2];
		}

		for (u32 c = 0; c < 3; ++c)
		{
			rotation[c] = columns[c].x;
			rotation[3 + c] = columns[c].y;
			rotation[6 + c] = columns[c].z;
		}
	}

	// Below this many draws an insertion sort is used: with no histograms to set up it takes half the radix sort's time on
	// 50-draw lists (ViewerPrepareBench, 100 draws), and the lists are short enough for its n^2.
	constexpr size_t DRAW_ORDER_RADIX_MINIMUM = 64;
	// The packed item of SortDrawOrderByDistance: the distance key in the high half, the draw index in the low half.
	constexpr u32 DRAW_ORDER_KEY_SHIFT = 32;
	constexpr u32 DRAW_ORDER_KEY_FIRST_BYTE = 4;
	constexpr u32 DRAW_ORDER_KEY_BYTES = 4;
	constexpr u32 BITS_PER_BYTE = 8;
	// The distance key of every NaN: above any non-negative float's bits (+infinity is 0x7F800000), and one value whatever
	// the NaN's sign or payload, so all NaNs tie and keep their list order.
	constexpr u32 NAN_DISTANCE_KEY = 0xFFFFFFFFu;

	// Insertion sort on the key half only: stable, and no histograms to set up for a handful of draws.
	void InsertionSortByKeyHalf(u64* keys, size_t count)
	{
		for (size_t i = 1; i < count; ++i)
		{
			const u64 item = keys[i];
			size_t j = i;

			while (j > 0 &&
				(keys[j - 1] >> DRAW_ORDER_KEY_SHIFT) > (item >> DRAW_ORDER_KEY_SHIFT))
			{
				keys[j] = keys[j - 1];
				--j;
			}

			keys[j] = item;
		}
	}

	// A stable sort of `drawOrder` by each draw's squared distance from `eye`, over the caller's buffer.
	// The order is ascending, or descending when `isFarthestFirst`.
	//
	// How it works:
	//   - Each distance is computed once and its float bits become an unsigned key.
	//   - A squared distance is never negative, so the bits of two of them compare as the floats do (+0 and up to +infinity).
	//   - The key goes in the high half of a u64 and the draw index in the low half.
	//   - A stable LSD radix sort over the four key bytes keeps equal distances in list order.
	//   - That is the same order as a stable comparison sort.
	//
	// NaN:
	//   - Every NaN distance (a NaN centre, of either sign and any payload) gets the one key NAN_DISTANCE_KEY.
	//   - That key is above +infinity's.
	//   - So NaNs come last nearest first and first farthest first, in list order among themselves.
	void SortDrawOrderByDistance
	(
		std::vector<u32>& drawOrder,
		const std::vector<core::Vec3>& centers,
		core::Vec3 eye,
		bool isFarthestFirst,
		std::vector<u64>& sortScratch
	)
	{
		const size_t count = drawOrder.size();

		if (count < 2)
		{
			return;
		}

		// the packed keys, then as many items of radix scratch
		sortScratch.resize(count * 2);
		u64* keys = sortScratch.data();
		const u32 flipBits = isFarthestFirst ? ~0u : 0u;

		for (size_t i = 0; i < count; ++i)
		{
			const u32 drawIndex = drawOrder[i];
			const f32 distance = SquaredDistance(centers[drawIndex], eye);
			u32 distanceBits = NAN_DISTANCE_KEY;

			if (!std::isnan(distance))
			{
				std::memcpy(&distanceBits, &distance, sizeof(distanceBits));
			}

			keys[i] = (static_cast<u64>(distanceBits ^ flipBits) << DRAW_ORDER_KEY_SHIFT) | drawIndex;
		}

		const u64* sorted = keys;

		if (count < DRAW_ORDER_RADIX_MINIMUM)
		{
			InsertionSortByKeyHalf(keys, count);
		}
		else
		{
			sorted = core::RadixSortLsb
			(
				keys,
				keys + count,
				static_cast<u32>(count),
				DRAW_ORDER_KEY_FIRST_BYTE,
				DRAW_ORDER_KEY_BYTES,
				[](u64 item, u32 byte)
				{
					return static_cast<u8>(item >> (byte * BITS_PER_BYTE));
				}
			);
		}

		for (size_t i = 0; i < count; ++i)
		{
			drawOrder[i] = static_cast<u32>(sorted[i]);
		}
	}

	// Position and colour of one alpha-blended pane.
	struct Pane
	{
		f32 x;
		f32 z;
		f32 m_Color[4];
	};

	// Transmission, volume and colour parameters of one glass sphere.
	struct Glass
	{
		f32 m_Transmission;
		f32 m_Roughness;
		f32 m_Thickness;
		f32 m_AttenuationDistance;
		f32 m_Color[3];
		f32 m_AttenuationColor[3];
	};
} // namespace

namespace
{
	// Translation and a per-axis scale (MakeAffine scales uniformly only): the panes and cards of the test scenes are flat boxes.
	core::Affine MakeBoxAffine(core::Vec3 position, core::Vec3 size)
	{
		core::Affine affine;
		affine.m_Values[0] = size.x;
		affine.m_Values[3] = position.x;
		affine.m_Values[5] = size.y;
		affine.m_Values[7] = position.y;
		affine.m_Values[10] = size.z;
		affine.m_Values[11] = position.z;

		return affine;
	}

	// Writes the three colour channels of one checker pixel; the marker cell is darkened to a quarter.
	void StoreCheckerColor(u8* pixel, const u8* color, bool isMarker)
	{
		for (u32 c = 0; c < 3; ++c)
		{
			pixel[c] = isMarker ? static_cast<u8>(color[c] / 4) : color[c];
		}
	}

	// A square-pattern image: `squares` x `squares` cells alternate between `colorA` and `colorB`; the first cell (top left) is
	// darkened so a rotation or a mirrored UV set is visible. When `holes` is set, colorB cells are fully transparent.
	render::ModelImage MakeCheckerImage(u32 size, u32 squares, const u8 (&colorA)[3], const u8 (&colorB)[3], bool holes)
	{
		render::ModelImage image;
		image.m_Width = size;
		image.m_Height = size;
		image.m_IsSrgb = true;
		image.m_Rgba.resize(static_cast<size_t>(size) * size * 4);
		const u32 cell = std::max(1u, size / squares);

		for (u32 y = 0; y < size; ++y)
		{
			for (u32 x = 0; x < size; ++x)
			{
				const u32 cellX = x / cell;
				const u32 cellY = y / cell;
				const bool isA = ((cellX + cellY) & 1u) == 0;
				const bool isMarker = cellX == 0 && cellY == 0;
				const u8* color = isA ? colorA : colorB;
				u8* pixel = &image.m_Rgba[(static_cast<size_t>(y) * size + x) * 4];

				StoreCheckerColor(pixel, color, isMarker);
				pixel[3] = holes && !isA ? 0 : 255;
			}
		}

		return image;
	}

	u32 AddMaterial(render::ModelAsset& model, const render::ModelMaterial& material)
	{
		model.m_Materials.push_back(material);

		return static_cast<u32>(model.m_Materials.size() - 1);
	}

	void AddInstance(render::ModelAsset& model, u32 primitive, u32 material, const core::Affine& transform)
	{
		model.m_Instances.push_back
		(
			{
				.m_Primitive = primitive,
				.m_Material = material,
				.m_WorldFromLocal = transform,
			}
		);
	}

	void SetColor(render::ModelMaterial& material, f32 red, f32 green, f32 blue, f32 alpha = 1.0f)
	{
		material.m_BaseColor[0] = red;
		material.m_BaseColor[1] = green;
		material.m_BaseColor[2] = blue;
		material.m_BaseColor[3] = alpha;
	}
} // namespace

namespace render
{
	void TextureTransformMatrix(const ModelTextureSlot& slot, f32 (&matrix)[6])
	{
		const f32 c = std::cos(slot.m_Rotation);
		const f32 s = std::sin(slot.m_Rotation);
		matrix[0] = c * slot.m_Scale[0];
		matrix[1] = s * slot.m_Scale[1];
		matrix[2] = slot.m_Offset[0];
		matrix[3] = -s * slot.m_Scale[0];
		matrix[4] = c * slot.m_Scale[1];
		matrix[5] = slot.m_Offset[1];
	}

	f32 DielectricF0FromIor(f32 ior)
	{
		const f32 ratio = (ior - 1.0f) / (ior + 1.0f);

		return ratio * ratio;
	}

	// One row `y` of the next mip level, filtered from `current` (a level of `width` x `height`).
	void FilterMipRow
	(
		const std::vector<u8>& current,
		u32 width,
		u32 height,
		render::TextureRole role,
		bool isSrgb,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		u32 y,
		u32 nextWidth,
		std::vector<u8>& next
	)
	{
		u8* destinationRow = &next[static_cast<size_t>(y) * nextWidth * MIP_CHANNEL_COUNT];

		FilterMipLevelRow(current.data(), width, height, y, nextWidth, role, isSrgb, decode, destinationRow);
	}

	ImageMipChain BuildImageMipChain
	(
		const render::ModelImage& image,
		TextureRole role,
		jobs::JobSystem* jobs,
		MipChainBase base
	)
	{
		ImageMipChain chain;

		const bool hasNoPixels = image.m_Rgba.empty();

		if (hasNoPixels || image.m_Width == 0 || image.m_Height == 0)
		{
			return chain;
		}

		chain.m_Levels.push_back(base == MipChainBase::COPIED ? image.m_Rgba : std::vector<u8>());
		// Looked up once, here: the jobs below only read it.
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode = core::SRGBDecodeTable();
		u32 width = image.m_Width;
		u32 height = image.m_Height;

		for (;;)
		{
			chain.m_Widths.push_back(width);
			chain.m_Heights.push_back(height);

			if (width == 1 && height == 1)
			{
				break;
			}

			const u32 nextWidth = std::max(1u, width / 2);
			const u32 nextHeight = std::max(1u, height / 2);
			std::vector<u8> next(static_cast<size_t>(nextWidth) * nextHeight * 4);
			// valid until `next` is appended below
			const std::vector<u8>& current = chain.m_Levels.size() == 1 ? image.m_Rgba : chain.m_Levels.back();

			const auto filterRows = [&](u32 begin, u32 end, u32)
			{
				for (u32 y = begin; y < end; ++y) // each task writes its own rows of `next`
				{
					FilterMipRow(current, width, height, role, image.m_IsSrgb, decode, y, nextWidth, next);
				}
			};

			jobs::ParallelFor(jobs, "model mip rows", nextHeight, MIP_ROWS_PER_JOB, filterRows);
			chain.m_Levels.push_back(std::move(next));
			width = nextWidth;
			height = nextHeight;
		}

		return chain;
	}

	void SortBackToFront
	(
		std::vector<u32>& drawOrder,
		const std::vector<core::Vec3>& centers,
		core::Vec3 eye,
		std::vector<u64>& sortScratch
	)
	{
		SortDrawOrderByDistance(drawOrder, centers, eye, true, sortScratch);
	}

	void SortFrontToBack
	(
		std::vector<u32>& drawOrder,
		const std::vector<core::Vec3>& centers,
		core::Vec3 eye,
		std::vector<u64>& sortScratch
	)
	{
		SortDrawOrderByDistance(drawOrder, centers, eye, false, sortScratch);
	}

	void DecomposeAffine(const core::Affine& matrix, f32 (&translation)[3], f32 (&rotation)[4], f32 (&scale)[3])
	{
		const f32* v = matrix.m_Values;
		translation[0] = v[3];
		translation[1] = v[7];
		translation[2] = v[11];

		// Column c of the linear part is the rotation's column c times scale c.
		for (u32 c = 0; c < 3; ++c)
		{
			scale[c] = std::sqrt(v[c] * v[c] + v[4 + c] * v[4 + c] + v[8 + c] * v[8 + c]);
		}

		// A mirroring matrix (negative determinant) has no rotation with all-positive scales: dividing by them would leave a
		// reflection in r, which no quaternion describes. Negating one scale (x, by convention) takes the reflection out.
		if (core::LinearDeterminant(matrix) < 0.0f)
		{
			scale[0] = -scale[0];
		}

		f32 r[9]; // rotation matrix, row-major

		for (u32 row = 0; row < 3; ++row)
		{
			for (u32 c = 0; c < 3; ++c)
			{
				r[row * 3 + c] = scale[c] != 0.0f ? v[row * 4 + c] / scale[c] : 0.0f;
			}
		}

		FillZeroScaleColumns(scale, r);

		const f32 trace = r[0] + r[4] + r[8];

		if (trace > 0.0f)
		{
			const f32 s = std::sqrt(trace + 1.0f) * 2.0f;
			rotation[3] = 0.25f * s;
			rotation[0] = (r[7] - r[5]) / s;
			rotation[1] = (r[2] - r[6]) / s;
			rotation[2] = (r[3] - r[1]) / s;
		}
		else if (r[0] > r[4] && r[0] > r[8])
		{
			const f32 s = std::sqrt(1.0f + r[0] - r[4] - r[8]) * 2.0f;
			rotation[3] = (r[7] - r[5]) / s;
			rotation[0] = 0.25f * s;
			rotation[1] = (r[1] + r[3]) / s;
			rotation[2] = (r[2] + r[6]) / s;
		}
		else if (r[4] > r[8])
		{
			const f32 s = std::sqrt(1.0f + r[4] - r[0] - r[8]) * 2.0f;
			rotation[3] = (r[2] - r[6]) / s;
			rotation[0] = (r[1] + r[3]) / s;
			rotation[1] = 0.25f * s;
			rotation[2] = (r[5] + r[7]) / s;
		}
		else
		{
			const f32 s = std::sqrt(1.0f + r[8] - r[0] - r[4]) * 2.0f;
			rotation[3] = (r[3] - r[1]) / s;
			rotation[0] = (r[2] + r[6]) / s;
			rotation[1] = (r[5] + r[7]) / s;
			rotation[2] = 0.25f * s;
		}
	}

	void ComputeModelBounds(render::ModelAsset& model)
	{
		if (model.m_Instances.empty())
		{
			model.m_BoundingSphere = {};

			return;
		}

		core::Vec3 low =
		{
			.x = 1e30f,
			.y = 1e30f,
			.z = 1e30f,
		};

		core::Vec3 high =
		{
			.x = -1e30f,
			.y = -1e30f,
			.z = -1e30f,
		};

		for (const ModelInstance& instance : model.m_Instances)
		{
			const core::Sphere sphere =
				TransformSphere(model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere, instance.m_WorldFromLocal);

			low =
			{
				.x = std::fmin(low.x, sphere.m_Center.x - sphere.m_Radius),
				.y = std::fmin(low.y, sphere.m_Center.y - sphere.m_Radius),
				.z = std::fmin(low.z, sphere.m_Center.z - sphere.m_Radius),
			};

			high =
			{
				.x = std::fmax(high.x, sphere.m_Center.x + sphere.m_Radius),
				.y = std::fmax(high.y, sphere.m_Center.y + sphere.m_Radius),
				.z = std::fmax(high.z, sphere.m_Center.z + sphere.m_Radius),
			};
		}

		const core::Vec3 centre = (low + high) * 0.5f;
		f32 radius = 0.0f;

		for (const ModelInstance& instance : model.m_Instances)
		{
			const core::Sphere sphere =
				TransformSphere(model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere, instance.m_WorldFromLocal);

			radius = std::fmax(radius, Length(sphere.m_Center - centre) + sphere.m_Radius);
		}

		model.m_BoundingSphere = { .m_Center = centre, .m_Radius = radius };
	}

	void RepeatModelInstances(render::ModelAsset& model, u32 instanceCount)
	{
		const size_t baseCount = model.m_Instances.size();

		if (baseCount == 0)
		{
			return;
		}

		const size_t copyCount = (instanceCount + baseCount - 1) / baseCount;
		size_t side = 1; // copies along each axis of the lattice

		while (side * side * side < copyCount)
		{
			++side;
		}

		const f32 spacing = std::fmax(model.m_BoundingSphere.m_Radius, 1e-3f) * 2.0f * REPEAT_SPACING_IN_DIAMETERS;
		model.m_Instances.reserve(instanceCount);

		for (size_t i = baseCount; i < instanceCount; ++i)
		{
			const size_t copy = i / baseCount;
			ModelInstance instance = model.m_Instances[i % baseCount];
			instance.m_WorldFromLocal.m_Values[3] += spacing * static_cast<f32>(copy % side);
			instance.m_WorldFromLocal.m_Values[7] += spacing * static_cast<f32>(copy / side % side);
			instance.m_WorldFromLocal.m_Values[11] += spacing * static_cast<f32>(copy / (side * side));

			model.m_Instances.push_back(instance);
		}

		model.m_Instances.resize(instanceCount);
		ComputeModelBounds(model);
	}

	render::ModelAsset MakeLitGridModel(u32 columns, u32 rows)
	{
		constexpr f32 GRID_SPACING = 1.15f; // MakeMaterialGridModel's sphere spacing
		constexpr f32 SPHERE_RADIUS = 0.5f;
		constexpr f32 GROUND_CLEARANCE = 0.25f; // between the lowest sphere and the ground
		constexpr f32 GROUND_SIZE = 10.0f;
		constexpr f32 CUBE_SIZE = 0.9f;
		constexpr f32 CUBE_YAW = 0.5f;
		constexpr f32 CUBE_FRONT_OFFSET = 1.8f; // towards the camera from the plane of the spheres
		render::ModelAsset model = MakeMaterialGridModel(columns, rows);
		model.m_Name = "lit material grid";
		const f32 groundHeight = -(0.5f * static_cast<f32>(rows - 1) * GRID_SPACING + SPHERE_RADIUS + GROUND_CLEARANCE);

		const u32 planePrimitive = static_cast<u32>(model.m_Primitives.size());
		model.m_Primitives.push_back
		(
			{
				.m_Mesh = MakeMesh(MeshShape::PLANE),
				.m_Material = NO_MODEL_INDEX,
			}
		);

		const u32 cubePrimitive = static_cast<u32>(model.m_Primitives.size());
		model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::CUBE), .m_Material = NO_MODEL_INDEX });

		render::ModelMaterial ground;
		ground.m_Name = "ground";
		ground.m_BaseColor[0] = ground.m_BaseColor[1] = ground.m_BaseColor[2] = 0.15f;
		ground.m_Metallic = 0.0f;
		ground.m_Roughness = 0.9f;
		ground.m_IsDoubleSided = true;
		const u32 groundMaterial = static_cast<u32>(model.m_Materials.size());
		model.m_Materials.push_back(ground);
		render::ModelMaterial block = ground;
		block.m_Name = "block";
		block.m_BaseColor[0] = 0.25f;
		block.m_BaseColor[1] = 0.45f;
		block.m_BaseColor[2] = 0.85f;
		block.m_Roughness = 0.5f;
		const u32 blockMaterial = static_cast<u32>(model.m_Materials.size());
		model.m_Materials.push_back(block);
		model.m_Instances.push_back
		(
			{
				.m_Primitive = planePrimitive,
				.m_Material = groundMaterial,
				.m_WorldFromLocal = core::MakeAffine
				(
					{
						.x = 0.0f,
						.y = groundHeight,
						.z = 0.0f,
					},
					0.0f,
					GROUND_SIZE
				),
			}
		);

		model.m_Instances.push_back
		(
			{
				.m_Primitive = cubePrimitive,
				.m_Material = blockMaterial,
				.m_WorldFromLocal = core::MakeAffine
				(
					{
						.x = 0.0f,
						.y = groundHeight + 0.5f * CUBE_SIZE,
						.z = CUBE_FRONT_OFFSET,
					},
					CUBE_YAW,
					CUBE_SIZE
				),
			}
		);

		ComputeModelBounds(model);

		return model;
	}

	render::ModelAsset MakeMaterialGridModel(u32 columns, u32 rows)
	{
		constexpr f32 SPACING = 1.15f;
		constexpr f32 MIN_ROUGHNESS = 0.05f;
		render::ModelAsset model;
		model.m_Name = "material grid";
		model.m_Primitives.push_back
		(
			{
				.m_Mesh = MakeMesh(MeshShape::SPHERE, 2),
				.m_Material = NO_MODEL_INDEX,
			}
		);

		for (u32 row = 0; row < rows; ++row)
		{
			for (u32 column = 0; column < columns; ++column)
			{
				const f32 roughnessT = columns > 1 ? static_cast<f32>(column) / static_cast<f32>(columns - 1) : 0.5f;
				const f32 metallicT = rows > 1 ? static_cast<f32>(row) / static_cast<f32>(rows - 1) : 0.0f;
				render::ModelMaterial material;
				material.m_Name = "grid";
				material.m_BaseColor[0] = 0.9f;
				material.m_BaseColor[1] = 0.35f;
				material.m_BaseColor[2] = 0.2f;
				material.m_Metallic = metallicT;
				material.m_Roughness = MIN_ROUGHNESS + (1.0f - MIN_ROUGHNESS) * roughnessT;
				const u32 materialIndex = static_cast<u32>(model.m_Materials.size());
				model.m_Materials.push_back(material);
				ModelInstance instance;
				instance.m_Primitive = 0;
				instance.m_Material = materialIndex;
				instance.m_WorldFromLocal = core::MakeAffine
				(
					{
						.x = (static_cast<f32>(column) - 0.5f * static_cast<f32>(columns - 1)) *
					SPACING,
						.y = (0.5f * static_cast<f32>(rows - 1) - static_cast<f32>(row)) * SPACING,
						.z = 0.0f,
					},
					0.0f,
					1.0f
				);

				model.m_Instances.push_back(instance);
			}
		}

		ComputeModelBounds(model);

		return model;
	}

	// The sphere, plane and cube primitives (in that order) every test scene below indexes by 0, 1 and 2.
	static void AddShapePrimitives(render::ModelAsset& model, u32 sphereDetail)
	{
		model.m_Primitives.push_back
		(
			{
				.m_Mesh = MakeMesh(MeshShape::SPHERE, sphereDetail),
				.m_Material = NO_MODEL_INDEX,
			}
		);

		model.m_Primitives.push_back
		(
			{
				.m_Mesh = MakeMesh(MeshShape::PLANE),
				.m_Material = NO_MODEL_INDEX,
			}
		);

		model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::CUBE), .m_Material = NO_MODEL_INDEX });
	}

	// A double-sided rough ground plane at `height`, `size` wide.
	static void AddGroundPlane(render::ModelAsset& model, u32 plane, const f32 (&color)[3], f32 roughness, f32 height, f32 size)
	{
		render::ModelMaterial ground;
		ground.m_Name = "ground";
		SetColor(ground, color[0], color[1], color[2]);
		ground.m_Metallic = 0.0f;
		ground.m_Roughness = roughness;
		ground.m_IsDoubleSided = true;
		AddInstance
		(
			model,
			plane,
			AddMaterial(model, ground),
			core::MakeAffine
			(
				{
					.x = 0.0f,
					.y = height,
					.z = 0.0f,
				},
				0.0f,
				size
			)
		);
	}

	// Opaque spheres behind the panes.
	static void AddAlphaBlendSpheres(render::ModelAsset& model, u32 sphere)
	{
		static constexpr f32 SPHERE_COLORS[3][3] =
		{
			{ 0.9f, 0.2f, 0.15f },
			{ 0.95f, 0.85f, 0.2f },
			{ 0.2f, 0.4f, 0.9f },
		};

		for (u32 i = 0; i < 3; ++i)
		{
			render::ModelMaterial material;
			material.m_Name = "sphere";
			SetColor(material, SPHERE_COLORS[i][0], SPHERE_COLORS[i][1], SPHERE_COLORS[i][2]);
			material.m_Metallic = 0.0f;
			material.m_Roughness = 0.35f;
			AddInstance
			(
				model,
				sphere,
				AddMaterial(model, material),
				core::MakeAffine
				(
					{
						.x = (static_cast<f32>(i) - 1.0f) * 1.2f,
						.y = 0.0f,
						.z = -0.4f,
					},
					0.0f,
					1.0f
				)
			);
		}
	}

	// Three panes of different tint and alpha in front of the spheres, overlapping each other. The nearest is added first on
	// purpose: the renderer must sort them, the order of the instances is not the drawing order.
	static void AddAlphaBlendPanes(render::ModelAsset& model, u32 box, f32 thickness)
	{
		static constexpr Pane PANES[3] =
		{
			{
				.x = 0.0f,
				.z = 1.0f,
				.m_Color = { 0.15f, 0.7f, 0.25f, 0.45f },
			},
			{
				.x = 0.6f,
				.z = 0.7f,
				.m_Color = { 0.9f, 0.2f, 0.2f, 0.5f },
			},
			{
				.x = -0.6f,
				.z = 0.4f,
				.m_Color = { 0.2f, 0.3f, 0.95f, 0.55f },
			},
		};

		for (const Pane& pane : PANES)
		{
			render::ModelMaterial material;
			material.m_Name = "glass";
			SetColor(material, pane.m_Color[0], pane.m_Color[1], pane.m_Color[2], pane.m_Color[3]);
			material.m_Metallic = 0.0f;
			material.m_Roughness = 0.1f;
			material.m_AlphaMode = AlphaMode::BLEND;
			material.m_IsDoubleSided = true;
			AddInstance
			(
				model,
				box,
				AddMaterial(model, material),
				MakeBoxAffine
				(
					{
						.x = pane.x,
						.y = 0.1f,
						.z = pane.z,
					},
					{
						.x = 1.3f,
						.y = 1.6f,
						.z = thickness,
					}
				)
			);
		}
	}

	render::ModelAsset MakeAlphaBlendModel()
	{
		constexpr f32 GROUND_HEIGHT = -0.8f;
		constexpr f32 GROUND_SIZE = 5.0f;
		constexpr f32 PANE_THICKNESS = 0.04f;
		const u8 orange[3] = { 240, 130, 40 };
		const u8 cream[3] = { 250, 240, 220 };
		const f32 groundColor[3] = { 0.12f, 0.12f, 0.13f };
		render::ModelAsset model;
		model.m_Name = "alpha blend";
		const u32 sphere = 0;
		const u32 plane = 1;
		const u32 box = 2;
		AddShapePrimitives(model, 2);
		model.m_Images.push_back(MakeCheckerImage(64, 4, orange, cream, true));
		AddGroundPlane(model, plane, groundColor, 0.9f, GROUND_HEIGHT, GROUND_SIZE);
		AddAlphaBlendSpheres(model, sphere);
		AddAlphaBlendPanes(model, box, PANE_THICKNESS);

		// An alpha-masked card: the transparent cells are cut out and do not cast a shadow.
		render::ModelMaterial card;
		card.m_Name = "masked card";
		card.m_BaseColorTexture.m_Image = 0;
		card.m_Metallic = 0.0f;
		card.m_Roughness = 0.6f;
		card.m_AlphaMode = AlphaMode::MASK;
		card.m_IsDoubleSided = true;
		AddInstance
		(
			model,
			box,
			AddMaterial(model, card),
			MakeBoxAffine
			(
				{
					.x = -2.4f,
					.y = 0.0f,
					.z = 0.3f,
				},
				{
					.x = 1.2f,
					.y = 1.2f,
					.z = PANE_THICKNESS,
				}
			)
		);

		ComputeModelBounds(model);

		return model;
	}

	// A backdrop of upright coloured stripes: whatever the glass shows through is easy to tell from where it comes.
	static void AddTransmissionStripes(render::ModelAsset& model, u32 box)
	{
		constexpr u32 STRIPE_COUNT = 6;
		constexpr f32 STRIPE_WIDTH = 1.0f;
		constexpr f32 BACKDROP_DEPTH = -1.6f;
		static constexpr f32 STRIPE_COLORS[STRIPE_COUNT][3] =
		{
			{ 0.9f, 0.15f, 0.12f },
			{ 0.95f, 0.75f, 0.1f },
			{ 0.15f, 0.7f, 0.2f },
			{ 0.1f, 0.6f, 0.85f },
			{ 0.25f, 0.2f, 0.8f },
			{ 0.85f, 0.25f, 0.65f },
		};

		for (u32 i = 0; i < STRIPE_COUNT; ++i)
		{
			render::ModelMaterial stripe;
			stripe.m_Name = "stripe";
			SetColor(stripe, STRIPE_COLORS[i][0], STRIPE_COLORS[i][1], STRIPE_COLORS[i][2]);
			stripe.m_Metallic = 0.0f;
			stripe.m_Roughness = 0.7f;
			const f32 x = (static_cast<f32>(i) - 0.5f * static_cast<f32>(STRIPE_COUNT - 1)) * STRIPE_WIDTH;
			AddInstance
			(
				model,
				box,
				AddMaterial(model, stripe),
				MakeBoxAffine
				(
					{
						.x = x,
						.y = 0.2f,
						.z = BACKDROP_DEPTH,
					},
					{
						.x = STRIPE_WIDTH,
						.y = 2.2f,
						.z = 0.1f,
					}
				)
			);
		}
	}

	// Five spheres in front: clear glass, tinted glass (volume attenuation), frosted glass (rough), a thin pane that bends
	// nothing, and an opaque white sphere for comparison.
	static void AddTransmissionGlasses(render::ModelAsset& model, u32 sphere, u32 box)
	{
		constexpr f32 SPHERE_SPACING = 1.25f;
		static constexpr Glass GLASSES[5] =
		{
			{
				.m_Transmission = 1.0f,
				.m_Roughness = 0.0f,
				.m_Thickness = 1.2f,
				.m_AttenuationDistance = NO_ATTENUATION_DISTANCE,
				.m_Color = { 1.0f, 1.0f, 1.0f },
				.m_AttenuationColor = { 1.0f, 1.0f, 1.0f },
			},
			{
				.m_Transmission = 1.0f,
				.m_Roughness = 0.0f,
				.m_Thickness = 1.2f,
				.m_AttenuationDistance = 0.6f,
				.m_Color = { 1.0f, 1.0f, 1.0f },
				.m_AttenuationColor = { 0.2f, 0.85f, 0.3f },
			},
			{
				.m_Transmission = 1.0f,
				.m_Roughness = 0.55f,
				.m_Thickness = 1.2f,
				.m_AttenuationDistance = NO_ATTENUATION_DISTANCE,
				.m_Color = { 1.0f, 1.0f, 1.0f },
				.m_AttenuationColor = { 1.0f, 1.0f, 1.0f },
			},
			{
				.m_Transmission = 1.0f,
				.m_Roughness = 0.0f,
				.m_Thickness = 0.0f,
				.m_AttenuationDistance = NO_ATTENUATION_DISTANCE,
				.m_Color = { 0.9f, 0.95f, 1.0f },
				.m_AttenuationColor = { 1.0f, 1.0f, 1.0f },
			},
			{
				.m_Transmission = 0.0f,
				.m_Roughness = 0.3f,
				.m_Thickness = 0.0f,
				.m_AttenuationDistance = NO_ATTENUATION_DISTANCE,
				.m_Color = { 0.9f, 0.9f, 0.9f },
				.m_AttenuationColor = { 1.0f, 1.0f, 1.0f },
			},
		};

		for (u32 i = 0; i < 5; ++i)
		{
			render::ModelMaterial material;
			material.m_Name = "glass";
			SetColor(material, GLASSES[i].m_Color[0], GLASSES[i].m_Color[1], GLASSES[i].m_Color[2]);
			material.m_Metallic = 0.0f;
			material.m_Roughness = GLASSES[i].m_Roughness;
			material.m_TransmissionFactor = GLASSES[i].m_Transmission;
			material.m_ThicknessFactor = GLASSES[i].m_Thickness;
			material.m_AttenuationDistance = GLASSES[i].m_AttenuationDistance;
			std::memcpy(material.m_AttenuationColor, GLASSES[i].m_AttenuationColor, sizeof material.m_AttenuationColor);

			const core::Vec3 position =
			{
				.x = (static_cast<f32>(i) - 2.0f) * SPHERE_SPACING,
				.y = 0.0f,
				.z = 0.0f,
			};

			u32 shape = sphere;
			core::Affine world = core::MakeAffine(position, 0.0f, 0.55f);

			if (i == 3)
			{
				shape = box;
				world = MakeBoxAffine
				(
					position,
					{
						.x = 0.9f,
						.y = 1.4f,
						.z = 0.04f,
					}
				);
			}

			AddInstance(model, shape, AddMaterial(model, material), world);
		}
	}

	render::ModelAsset MakeTransmissionModel()
	{
		constexpr f32 GROUND_HEIGHT = -0.9f;
		constexpr f32 GROUND_SIZE = 6.0f;
		const f32 groundColor[3] = { 0.5f, 0.5f, 0.52f };
		render::ModelAsset model;
		model.m_Name = "transmission";
		const u32 sphere = 0;
		const u32 plane = 1;
		const u32 box = 2;
		AddShapePrimitives(model, 3);
		AddGroundPlane(model, plane, groundColor, 0.8f, GROUND_HEIGHT, GROUND_SIZE);
		AddTransmissionStripes(model, box);
		AddTransmissionGlasses(model, sphere, box);
		ComputeModelBounds(model);

		return model;
	}

	render::ModelAsset MakeNormalMapModel()
	{
		constexpr u32 IMAGE_SIZE = 128;
		constexpr u32 CELL_SIZE = 16; // one dome per cell
		// how far the dome edge tilts the normal (1 = 45 degrees at the rim)
		constexpr f32 DOME_SLOPE = 0.9f;
		render::ModelAsset model;
		model.m_Name = "normal map";
		model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::SPHERE, 4), .m_Material = 0 });
		render::ModelImage image;
		image.m_Width = IMAGE_SIZE;
		image.m_Height = IMAGE_SIZE;
		image.m_IsSrgb = false; // normals are data, not colour
		image.m_Rgba.resize(static_cast<size_t>(IMAGE_SIZE) * IMAGE_SIZE * 4);
		const f32 radius = 0.5f * static_cast<f32>(CELL_SIZE);

		for (u32 y = 0; y < IMAGE_SIZE; ++y)
		{
			for (u32 x = 0; x < IMAGE_SIZE; ++x)
			{
				// Position inside the cell relative to its centre, in cell radii. Image rows grow downwards, the normal's green channel
				// points up the image: a dome tilts the normal away from its centre, so green is the negated row offset.
				const f32 dx = (static_cast<f32>(x % CELL_SIZE) + 0.5f - radius) / radius;
				const f32 dy = (static_cast<f32>(y % CELL_SIZE) + 0.5f - radius) / radius;
				const f32 distanceSquared = dx * dx + dy * dy;
				const bool isInsideDome = distanceSquared < 1.0f;
				const f32 nx = isInsideDome ? dx * DOME_SLOPE : 0.0f;
				const f32 ny = isInsideDome ? -dy * DOME_SLOPE : 0.0f;
				const f32 nz = isInsideDome ? std::sqrt(std::fmax(0.0f, 1.0f - nx * nx - ny * ny)) : 1.0f;

				const f32 length = std::sqrt(nx * nx + ny * ny + nz * nz);
				u8* pixel = &image.m_Rgba[(static_cast<size_t>(y) * IMAGE_SIZE + x) * 4];
				pixel[0] = static_cast<u8>(std::lround((nx / length * 0.5f + 0.5f) * 255.0f));
				pixel[1] = static_cast<u8>(std::lround((ny / length * 0.5f + 0.5f) * 255.0f));
				pixel[2] = static_cast<u8>(std::lround((nz / length * 0.5f + 0.5f) * 255.0f));
				pixel[3] = 255;
			}
		}

		model.m_Images.push_back(image);
		render::ModelMaterial material;
		material.m_Name = "bumps";
		SetColor(material, 0.8f, 0.55f, 0.25f);
		material.m_Metallic = 0.0f;
		material.m_Roughness = 0.45f;
		material.m_NormalTexture.m_Image = 0;
		model.m_Materials.push_back(material);
		AddInstance
		(
			model,
			0,
			0,
			core::MakeAffine
			(
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				0.0f,
				1.0f
			)
		);

		ComputeModelBounds(model);

		return model;
	}

	// Top row: the checker under five texture transforms.
	static void AddTextureTransformRow(render::ModelAsset& model, u32 columns, f32 spacing)
	{
		for (u32 column = 0; column < columns; ++column)
		{
			render::ModelMaterial material;
			material.m_Name = "transform";
			material.m_Metallic = 0.0f;
			material.m_Roughness = 0.5f;
			material.m_BaseColorTexture.m_Image = 0;
			ModelTextureSlot& slot = material.m_BaseColorTexture;
			u32 primitive = 0;

			switch (column)
			{
				case 1: slot.m_Scale[0] = slot.m_Scale[1] = 2.0f; break;
				case 2:
					slot.m_Rotation = 0.6f;
					slot.m_Scale[0] = slot.m_Scale[1] = 1.5f;
					break;
				case 3:
					slot.m_Offset[0] = 0.25f;
					slot.m_Offset[1] = 0.125f;
					slot.m_Scale[0] = 1.5f;
					slot.m_Sampler = 0; // mirrored in u, clamped in v: the offset shows the sampler
					break;
				case 4:
					slot.m_TexCoord = 1;
					primitive = 1;
					break;
				default: break;
			}

			const f32 x = (static_cast<f32>(column) - 0.5f * static_cast<f32>(columns - 1)) * spacing;
			AddInstance
			(
				model,
				primitive,
				AddMaterial(model, material),
				core::MakeAffine
				(
					{
						.x = x,
						.y = 0.6f * spacing,
						.z = 0.0f,
					},
					0.0f,
					1.0f
				)
			);
		}
	}

	// Bottom row: a rough red base under a clearcoat of growing weight (the last one with a rougher coat).
	static void AddClearcoatRow(render::ModelAsset& model, u32 columns, f32 spacing)
	{
		for (u32 column = 0; column < columns; ++column)
		{
			render::ModelMaterial material;
			material.m_Name = "clearcoat";
			SetColor(material, 0.55f, 0.03f, 0.03f);
			material.m_Metallic = 0.0f;
			material.m_Roughness = 0.8f;
			material.m_ClearcoatFactor = static_cast<f32>(column) / static_cast<f32>(columns - 1);
			material.m_ClearcoatRoughness = column == columns - 1 ? 0.25f : 0.03f;
			const f32 x = (static_cast<f32>(column) - 0.5f * static_cast<f32>(columns - 1)) * spacing;
			AddInstance
			(
				model,
				0,
				AddMaterial(model, material),
				core::MakeAffine
				(
					{
						.x = x,
						.y = -0.6f * spacing,
						.z = 0.0f,
					},
					0.0f,
					1.0f
				)
			);
		}
	}

	render::ModelAsset MakeClearcoatTransformModel()
	{
		constexpr u32 COLUMNS = 5;
		constexpr f32 SPACING = 1.15f;
		const u8 blue[3] = { 40, 90, 220 };
		const u8 cream[3] = { 250, 240, 220 };
		render::ModelAsset model;
		model.m_Name = "clearcoat and texture transform";
		model.m_Primitives.push_back
		(
			{
				.m_Mesh = MakeMesh(MeshShape::SPHERE, 2),
				.m_Material = NO_MODEL_INDEX,
			}
		);

		// The sphere that reads UV set 1: the same mesh with the UVs turned a quarter (v, 1 - u), so the marker corner moves.
		ModelPrimitive turned = model.m_Primitives[0];

		for (const Vertex& vertex : turned.m_Mesh.m_Vertices)
		{
			turned.m_SecondUv.push_back(vertex.m_Uv[1]);
			turned.m_SecondUv.push_back(1.0f - vertex.m_Uv[0]);
		}

		model.m_Primitives.push_back(turned);
		model.m_Images.push_back(MakeCheckerImage(64, 4, blue, cream, false));
		model.m_Samplers.push_back
		(
			{
				.m_WrapU = SamplerWrap::MIRRORED_REPEAT,
				.m_WrapV = SamplerWrap::CLAMP_TO_EDGE,
			}
		);

		AddTextureTransformRow(model, COLUMNS, SPACING);
		AddClearcoatRow(model, COLUMNS, SPACING);
		ComputeModelBounds(model);

		return model;
	}
} // namespace render
