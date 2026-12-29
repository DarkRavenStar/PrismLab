// Source/Render/IBL.h
// Image based lighting data, built on the CPU (host-free, deterministic, the same bytes feed Direct3D 12 and Vulkan):
//   * a source environment as a cube map of linear radiance, from a procedural sky or an equirectangular .hdr image;
//   * diffuse irradiance as 9 spherical-harmonics coefficients (the shader evaluates a quadratic polynomial, no texture);
//   * a specular cube map prefiltered with the GGX distribution, one roughness per mip level (importance sampling);
//   * the split-sum BRDF lookup table (scale and bias of F0 over NdotV and roughness).
// Cube faces follow the Direct3D/Vulkan order +X -X +Y -Y +Z -Z, texel row 0 on top; CubeDirection() is the one place that
// defines which direction a texel stands for, and the shaders sample with that same direction.

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/HalfFloat.h" // FloatToHalf: the float tables are uploaded as half-float textures
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace jobs
{
	struct JobSystem;
} // namespace jobs

namespace render
{
	inline constexpr u32 CUBE_FACE_COUNT = 6;
	inline constexpr u32 SH_COEFFICIENT_COUNT = 9;

	// Linear RGB radiance of a simple sky: zenith/horizon/ground gradient plus a soft sun disc. Colours and the direction are
	// f32[3] (not core::Vec3) so metagen can reflect them; ColorOf / DirectionOf give the core::Vec3 view.
	META_STRUCT(inspect)

	struct SkyDesc
	{
		META_PROPERTY(ui.drag, min = 0.0f, step = 0.01f, tooltip = "Linear RGB radiance straight up")
		f32 m_Zenith[3] = { 0.10f, 0.25f, 0.60f };

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.01f, tooltip = "Linear RGB radiance at the horizon")
		f32 m_Horizon[3] = { 0.65f, 0.75f, 0.90f };

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.01f, tooltip = "Linear RGB radiance straight down")
		f32 m_Ground[3] = { 0.12f, 0.10f, 0.08f };

		META_PROPERTY(ui.drag, step = 0.01f, tooltip = "Direction towards the sun; normalised on use")
		f32 m_SunDirection[3] = { 0.4f, 0.7f, 0.3f };

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.5f, tooltip = "Linear RGB radiance of the sun disc")
		f32 m_SunRadiance[3] = { 40.0f, 36.0f, 30.0f };

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 1.5f,
			step = 0.005f,
			tooltip = "Radians; the disc fades out over the same width again"
		)
		f32 m_SunAngularRadius = 0.12f;
	};

	inline core::Vec3 Vec3Of(const f32 (&values)[3])
	{
		return { values[0], values[1], values[2] };
	}

	// direction must be a unit vector; the result is linear RGB radiance.
	core::Vec3 EvaluateSky(const SkyDesc& sky, core::Vec3 direction);

	// Linear radiance in 6 faces of size x size texels, 4 floats per texel (alpha unused, 1).
	struct EnvironmentCube
	{
		u32 m_Size = 0;
		std::vector<f32> m_Rgba; // face-major: ((face * size + row) * size + column) * 4
	};

	// The direction the centre of texel (column, row) of `face` looks along, normalised.
	core::Vec3 CubeDirection(u32 face, u32 column, u32 row, u32 size);

	// Nearest-texel lookup of the radiance seen along `direction`.
	core::Vec3 SampleCube(const EnvironmentCube& cube, core::Vec3 direction);

	void RenderSkyToCube(const SkyDesc& sky, u32 size, EnvironmentCube& cube);

	inline constexpr u32 MAXIMUM_SOURCE_WIDTH_FACTOR = 4; // in faces of the cube
	// The width of the averaged image: about one pixel for a texel in the middle of a face, which spans 2 / size of the 2 pi.
	inline constexpr u32 AVERAGED_WIDTH_FACTOR = 4;

	// Equirectangular image to a cube map.
	//
	// Input:
	//   - 3 floats per pixel, row 0 on top.
	//   - Longitude 0 is at the image centre looking down -Z, like most HDRI files.
	//   - `yawRadians` turns the environment around the up (+Y) axis.
	//
	// Lookup:
	//   - It is bilinear. `isSmooth` makes it Catmull-Rom (never below zero).
	//   - Use that for a cube that is looked at directly and magnified: bilinear then shows the source's pixels as blocks.
	//   - The lighting bakes, which blur the cube anyway, do not need it.
	//
	// Large sources:
	//   - An image more than MAXIMUM_SOURCE_WIDTH_FACTOR times as wide as a face is averaged down first.
	//   - Why: a lookup reads a few pixels, and a small light between two lookups would be lost.
	void ConvertEquirectangularToCube
	(
		const f32* rgb,
		u32 width,
		u32 height,
		f32 yawRadians,
		u32 size,
		EnvironmentCube& cube,
		bool isSmooth = false
	);

	// The bundled studio environment: a CC0 equirectangular OpenEXR (ZIP compressed half floats, which the vendored tinyexr
	// reads), the default showcase lighting of the viewer and of the render tool; the procedural sky stays the fallback when no
	// file can be found or read. The path is relative to the repository root.
	inline constexpr std::string_view STUDIO_ENVIRONMENT_PATHS[] =
	{
		"Assets/Studio.exr",
	};

	// Looks for a studio environment file in `startDirectory` (the current directory when null) and its parents.
	//
	// Why:
	//   - So a program started from the repository, from a build folder inside it or from next to the assets finds it.
	//
	// Search:
	//   - The first path of STUDIO_ENVIRONMENT_PATHS that exists in the nearest directory wins.
	//   - False when no parent has one.
	//   - The walk goes up to the root of the drive.
	//     So a file with such a relative path in an unrelated parent folder is picked up too.
	//   - Both paths are UTF-8.
	bool FindStudioEnvironment(std::string& path, const char* startDirectory = nullptr);

	// Reads a Radiance .hdr or an OpenEXR file (either is recognised by its bytes) as an equirectangular image and converts it to a
	// cube of `size` (ConvertEquirectangularToCube, `yawRadians` turns it around +Y). False, with a message on stderr, when the
	// file cannot be read or decoded; `cube` is then unchanged. `allocator` owns temporary file bytes and decoded RGB;
	// both are freed before return. The cube's persistent vector still uses the global heap.
	bool LoadEnvironmentCube
	(
		const char* path,
		f32 yawRadians,
		u32 size,
		EnvironmentCube& cube,
		bool isSmooth = false,
		core::Allocator allocator = core::HeapAllocator()
	);

	META_STRUCT(inspect)

	struct IBLDesc
	{
		META_PROPERTY(min = 4, max = 1024, tooltip = "Edge of mip 0 of the specular cube")
		u32 m_SpecularSize = 128;

		// mip i is prefiltered for roughness i / (m_SpecularMipCount - 1); 8 reaches 1 texel from 128
		META_PROPERTY(min = 1, max = 12, tooltip = "Mip i is prefiltered for roughness i / (count - 1)")
		u32 m_SpecularMipCount = 8;

		META_PROPERTY(min = 1, max = 4096, tooltip = "GGX importance samples per texel")
		u32 m_SpecularSampleCount = 96;

		META_PROPERTY(min = 4, max = 1024, tooltip = "Edge of the BRDF lookup table")
		u32 m_LutSize = 64;

		META_PROPERTY(min = 1, max = 4096, tooltip = "Samples per texel of the BRDF lookup table")
		u32 m_BrdfLutSampleCount = 128;
	};

	struct BakedIBL
	{
		// E(n) / pi for the cosine lobe: radiance * albedo = albedo * sum(m_Sh[i] * basis_i(n)); rgb in xyz, w unused.
		f32 m_ShIrradiance[SH_COEFFICIENT_COUNT][4] = {};
		u32 m_SpecularSize = 0;
		u32 m_SpecularMipCount = 0;
		// mips in order, each CUBE_FACE_COUNT * size * size texels of 4 floats
		std::vector<f32> m_PrefilteredSpecular;
		// The environment as the viewer's visible backdrop, one level, CUBE_FACE_COUNT * m_BackgroundSize^2 texels of 4 floats. The
		// specular cube's mip 0 is the source squeezed to the (small) lighting size; a backdrop is looked at directly, so a caller that
		// shows it may bake it larger. Empty = the backdrop is drawn from the specular cube's mip 0.
		u32 m_BackgroundSize = 0;
		std::vector<f32> m_Background;
		u32 m_LutSize = 0;
		// row = NdotV (0..1), column = roughness (0..1), 2 floats: scale, bias
		std::vector<f32> m_BrdfLut;
	};

	// Evaluates the 9 real SH basis functions for a unit direction.
	void EvaluateShBasis(core::Vec3 direction, f32 (&basis)[SH_COEFFICIENT_COUNT]);

	// Builds irradiance SH, prefiltered specular mips and the BRDF table from `source`. With `jobSystem` the work runs on it (SH
	// projection per face, specular mips by cube lines, BRDF table by rows); without, on the calling thread. Both give the same
	// bytes: every output value is written by one job and the SH partial sums are added in a fixed order.
	void BuildIBL(const EnvironmentCube& source, const IBLDesc& desc, BakedIBL& out, jobs::JobSystem* jobSystem = nullptr);

	// A larger bake for pictures that are looked at closely (the render tool's captures, the README showcase): a 256 texel
	// specular cube with the 9 mips down to 1 texel, 128 GGX samples per texel. Baked on a job system it takes a fraction of a second.
	IBLDesc MakeShowcaseIBLDesc();

	// One texel of TextureFormat::RG11B10F, red in the low bits: every channel has the exponent range of a half and no sign,
	// with 6 mantissa bits for red and green and 5 for blue. Rounds to nearest even. Negative values and NaN become 0;
	// anything above the channel's largest finite number (65024, blue 64512), infinity too, becomes that number, so a very
	// bright texel never turns into infinity.
	u32 PackRg11B10(f32 red, f32 green, f32 blue);

	// Offset in floats of mip `mip` inside BakedIBL::m_PrefilteredSpecular, and its edge in texels.
	u64 SpecularMipOffset(const BakedIBL& ibl, u32 mip);

	u32 SpecularMipSize(const BakedIBL& ibl, u32 mip);

	// True when the specular mips and the BRDF table have exactly the sizes their dimensions imply (what the uploads read).
	bool IsValidBakedIBL(const BakedIBL& ibl);
} // namespace render
