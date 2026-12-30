// Source/Render/Tests/MaterialGPUTest.cpp
// Golden comparison of the material compiler's two evaluators, per fixture, on every backend.
// They are the CPU interpreter (material::Interpret) and the generated HLSL running on the GPU.
//
// For each fixture:
//   - The material graph is lowered and optimised, then compiled by DXC through the shader service.
//   - The dump pass evaluates it on a 32 x 32 grid.
//   - Every surface field of every pixel is compared with the interpreter at the same shading inputs.
//   - A value edit (parameter block rewrite, no recompile) and a final lit preview are checked as well.
//
// Random graphs (Source/Material/Tests/RandomMaterial.h):
//   - They are compared the same way, where a rounding difference cannot decide the result.
//   - PRISMLAB_RANDOM_GPU_SEEDS=<count> draws more of them (0: none).
//   - PRISMLAB_RANDOM_GPU_FIRST_SEED=<seed> starts elsewhere.
//
// Usage:
//   PrismLabRenderMaterialGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan] [--out DIR]
//   exit 0 = pass, 1 = fail, 77 = skipped

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Core/Arena.h"
#include "Core/TrackingAllocator.h"
#include "Material/Compiler.h"
#include "Material/HLSLBackend.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderService.h"
#include "Material/Tests/RandomMaterial.h"
#include "Material/Tests/SurfaceNumbers.h"
#include "Reflect/Registry.h"
#include "Render/Device.h"
#include "Render/EditorPreview.h"
#include "Render/FrameGraph/FrameGraphExecutor.h"
#include "Render/IBL.h"
#include "Render/MaterialPreview.h"
#include "Render/MaterialProgram.h"
#include "Render/ModelAsset.h"
#include "Render/ModelViewer.h"
#include "Render/Renderer.h"
#include "Render/Tangents.h"
#include "Test/RandomSource.h"

// 1 where the build has to make the shader blobs and has DXC (Tests/CMakeLists.txt, PRISMLAB_REQUIRE_DXC).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	// the first preview compile, DXC cache cleared, on a loaded machine
	constexpr u64 PREVIEW_COMPILE_DEADLINE_MILLISECONDS = 60000;
	constexpr u32 PREVIEW_POLL_MILLISECONDS = 10;
	constexpr u32 PREVIEW_RESIZE_WIDTH = 640;
	constexpr u32 PREVIEW_RESIZE_HEIGHT = 360;
	// frames a new size may take to settle (render::PANEL_RENDER_SETTLE_FRAMES), with some to spare
	constexpr u32 PREVIEW_RESIZE_FRAME_COUNT = 64;
	constexpr u32 GRID_SIZE = 32;
	// The interpreter and the GPU use the same formulas; the differences left are rounding of pow / normalize / interpolation.
	constexpr f32 TOLERANCE_ABSOLUTE = 2e-4f;
	constexpr f32 TOLERANCE_RELATIVE = 5e-4f;
	// The lit preview of RunFixture: its size, its clear colour in 8 bits (red and green; the shown colours are far from
	// it) and how far a pixel may be from that colour and still count as background. The sphere must cover more than one
	// part in COVERED_PIXEL_DIVISOR of the picture.
	constexpr u32 LIT_PREVIEW_SIZE = 128;
	constexpr int PREVIEW_BACKGROUND_RED = 18;
	constexpr int PREVIEW_BACKGROUND_GREEN = 19;
	constexpr int PREVIEW_BACKGROUND_TOLERANCE = 8;
	constexpr u32 COVERED_PIXEL_DIVISOR = 8;

	const material::NodeCatalog& Catalog()
	{
		static material::NodeCatalog catalog = []
		{
			reflect::Registry registry = reflect::MakeRegistry();
			material::RegisterNodeRecords(registry);
			material::NodeCatalog builtCatalog;
			std::string errors;

			if (!material::BuildNodeCatalog(registry, builtCatalog, &errors))
			{
				std::printf("catalogue errors:\n%s", errors.c_str());
			}

			return builtCatalog;
		}();

		return catalog;
	}

	// A material graph under construction (mirrors the helper of Source/Material/Tests).
	struct Fixture
	{
		const char* m_Name = "";
		bool m_SamplesTexture = false;
		graph::Graph m_Graph = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults m_Defaults;
		bool m_IsValid = true;

		~Fixture()
		{
			graph::DestroyGraph(m_Graph);
		}

		graph::NodeHandle AddNode(const char* typeName)
		{
			graph::NodeHandle n;
			m_IsValid &= material::AddMaterialNode(m_Graph, Catalog(), material::FindNodeType(Catalog(), typeName), &n) ==
				graph::Error::NONE;

			return n;
		}

		void AddLink(graph::NodeHandle from, u32 outputIndex, graph::NodeHandle to, u32 in)
		{
			m_IsValid &= graph::AddLink
			(
				m_Graph,
				graph::FindSocket(m_Graph, from, graph::Direction::OUTPUT, outputIndex),
				graph::FindSocket(m_Graph, to, graph::Direction::INPUT, in),
				nullptr
			) == graph::Error::NONE;
		}

		void SetInputDefault(graph::NodeHandle node, u32 inputIndex, f32 x, f32 y = 0.0f, f32 z = 0.0f)
		{
			material::SetDefault
			(
				m_Defaults,
				graph::FindSocket(m_Graph, node, graph::Direction::INPUT, inputIndex),
				{
					.x = x,
					.y = y,
					.z = z,
					.w = 0.0f,
				}
			);
		}

		// OpenPbrSurface inputs: 0 base_color, 1 base_metalness, 2 specular_roughness, 3 ior, 4 emission, 5 normal, 6 opacity.
		graph::NodeHandle AddSurfaceAndOutput
		(
			graph::NodeHandle base,
			graph::NodeHandle metal,
			graph::NodeHandle rough,
			graph::NodeHandle emission
		)
		{
			const graph::NodeHandle surface = AddNode("OpenPbrSurface");
			AddLink(base, 0, surface, 0);
			AddLink(metal, 0, surface, 1);
			AddLink(rough, 0, surface, 2);
			AddLink(emission, 0, surface, 4);
			const graph::NodeHandle output = AddNode("MaterialOutput");
			AddLink(surface, 0, output, 0);

			return surface;
		}
	};

	// Constants only: orange metal.
	// Returns the surface node.
	graph::NodeHandle BuildOrangeMetalSurface(Fixture& fixture)
	{
		fixture.m_Name = "orange_metal";
		const graph::NodeHandle base = fixture.AddNode("RGB");
		fixture.SetInputDefault(base, 0, 0.9f, 0.4f, 0.1f);
		const graph::NodeHandle metal = fixture.AddNode("Value");
		fixture.SetInputDefault(metal, 0, 1.0f);
		const graph::NodeHandle rough = fixture.AddNode("Value");
		fixture.SetInputDefault(rough, 0, 0.3f);
		const graph::NodeHandle emission = fixture.AddNode("RGB");
		fixture.SetInputDefault(emission, 0, 0.0f, 0.0f, 0.0f);

		return fixture.AddSurfaceAndOutput(base, metal, rough, emission);
	}

	void BuildOrangeMetal(Fixture& fixture)
	{
		BuildOrangeMetalSurface(fixture);
	}

	// A real texture: ImageTexture samples slot 0 at uv * 2 (bilinear, repeat); the test binds a 4 x 4 image there.
	// Roughness comes from the sampled colour's green channel through a Multiply.
	void BuildImageTexture(Fixture& fixture)
	{
		fixture.m_Name = "image_texture";
		fixture.m_SamplesTexture = true;
		const graph::NodeHandle uv = fixture.AddNode("TextureCoordinate");
		const graph::NodeHandle texture = fixture.AddNode("ImageTexture");
		fixture.AddLink(uv, 0, texture, 0);
		fixture.SetInputDefault(texture, 1, 2.0f);
		fixture.SetInputDefault(texture, 2, 0.0f);
		const graph::NodeHandle metal = fixture.AddNode("Value");
		fixture.SetInputDefault(metal, 0, 0.0f);
		const graph::NodeHandle split = fixture.AddNode("SeparateXyz");
		fixture.AddLink(texture, 0, split, 0);
		const graph::NodeHandle rough = fixture.AddNode("Multiply");
		fixture.AddLink(split, 1, rough, 0);
		fixture.SetInputDefault(rough, 1, 0.8f);
		const graph::NodeHandle emission = fixture.AddNode("RGB");
		fixture.SetInputDefault(emission, 0, 0.0f, 0.0f, 0.0f);
		fixture.AddSurfaceAndOutput(texture, metal, rough, emission);
	}

	// Attributes and a builtin: checker texture (uv), Fresnel against the view, mixed colour; roughness from the normal.
	void BuildCheckerFresnel(Fixture& fixture)
	{
		fixture.m_Name = "checker_fresnel";
		const graph::NodeHandle uv = fixture.AddNode("TextureCoordinate");
		const graph::NodeHandle tex = fixture.AddNode("CheckerTexture");
		fixture.AddLink(uv, 0, tex, 0);
		fixture.SetInputDefault(tex, 1, 8.0f);
		const graph::NodeHandle fresnel = fixture.AddNode("Fresnel");
		fixture.SetInputDefault(fresnel, 0, 1.45f);
		const graph::NodeHandle tint = fixture.AddNode("RGB");
		fixture.SetInputDefault(tint, 0, 0.1f, 0.5f, 0.9f);
		const graph::NodeHandle mix = fixture.AddNode("MixColor");
		fixture.AddLink(fresnel, 0, mix, 0);
		fixture.AddLink(tex, 0, mix, 1);
		fixture.AddLink(tint, 0, mix, 2);
		const graph::NodeHandle metal = fixture.AddNode("Value");
		fixture.SetInputDefault(metal, 0, 0.0f);
		const graph::NodeHandle normal = fixture.AddNode("GeometryNormal");
		const graph::NodeHandle split = fixture.AddNode("SeparateXyz");
		fixture.AddLink(normal, 0, split, 0);
		const graph::NodeHandle rough = fixture.AddNode("Multiply"); // roughness = n.z * 0.5
		fixture.AddLink(split, 2, rough, 0);
		fixture.SetInputDefault(rough, 1, 0.5f);
		const graph::NodeHandle emission = fixture.AddNode("RGB");
		fixture.SetInputDefault(emission, 0, 0.0f, 0.0f, 0.0f);
		fixture.AddSurfaceAndOutput(mix, metal, rough, emission);
	}

	// Every math node and the geometry inputs: division by zero, power, clamp, normalize, dot, combine (the "full" fixture of
	// the material tests, with its parameters).
	void BuildFullGraph(Fixture& fixture)
	{
		fixture.m_Name = "full";
		const graph::NodeHandle uv = fixture.AddNode("TextureCoordinate");
		const graph::NodeHandle tex = fixture.AddNode("CheckerTexture");
		fixture.AddLink(uv, 0, tex, 0);
		fixture.SetInputDefault(tex, 1, 4.0f);
		const graph::NodeHandle fresnel = fixture.AddNode("Fresnel");
		const graph::NodeHandle red = fixture.AddNode("RGB");
		fixture.SetInputDefault(red, 0, 1.0f, 0.0f, 0.0f);
		const graph::NodeHandle mix = fixture.AddNode("MixColor");
		fixture.AddLink(fresnel, 0, mix, 0);
		fixture.AddLink(tex, 0, mix, 1);
		fixture.AddLink(red, 0, mix, 2);
		const graph::NodeHandle divide = fixture.AddNode("Divide");
		fixture.SetInputDefault(divide, 1, 0.0f);
		const graph::NodeHandle power = fixture.AddNode("Power");
		fixture.SetInputDefault(power, 0, 0.5f);
		fixture.SetInputDefault(power, 1, 2.0f);
		const graph::NodeHandle add = fixture.AddNode("Add");
		fixture.AddLink(power, 0, add, 0);
		fixture.SetInputDefault(add, 1, 1.0f);
		const graph::NodeHandle clamp = fixture.AddNode("Clamp");
		fixture.AddLink(add, 0, clamp, 0);
		const graph::NodeHandle combine = fixture.AddNode("CombineXyz");
		fixture.SetInputDefault(combine, 0, 3.0f);
		fixture.SetInputDefault(combine, 2, 4.0f);
		const graph::NodeHandle normalize = fixture.AddNode("Normalize");
		fixture.AddLink(combine, 0, normalize, 0);
		const graph::NodeHandle separate = fixture.AddNode("SeparateXyz");
		fixture.AddLink(normalize, 0, separate, 0);
		const graph::NodeHandle normal = fixture.AddNode("GeometryNormal");
		const graph::NodeHandle viewDirection = fixture.AddNode("ViewDirection");
		const graph::NodeHandle dot = fixture.AddNode("DotProduct");
		fixture.AddLink(normal, 0, dot, 0);
		fixture.AddLink(viewDirection, 0, dot, 1);
		const graph::NodeHandle emission = fixture.AddNode("CombineXyz");
		fixture.AddLink(separate, 0, emission, 0);
		fixture.AddLink(dot, 0, emission, 1);
		const graph::NodeHandle surface = fixture.AddNode("OpenPbrSurface");
		fixture.AddLink(mix, 0, surface, 0);
		fixture.AddLink(divide, 0, surface, 1);
		fixture.AddLink(clamp, 0, surface, 2);
		fixture.AddLink(emission, 0, surface, 4);
		const graph::NodeHandle output = fixture.AddNode("MaterialOutput");
		fixture.AddLink(surface, 0, output, 0);
	}

	// The math nodes with their own ops, in the order BuildMathGraph creates them.
	enum class MathNode : u8
	{
		ABSOLUTE,
		MAXIMUM,
		SQUARE_ROOT,
		MINIMUM,
		SINE,
		COSINE,
		FLOOR,
		FRACTION,
		SMOOTH_STEP,
		REMAP,
		LENGTH,
		COUNT,
	};
	constexpr u32 MATH_NODE_COUNT = static_cast<u32>(MathNode::COUNT);

	struct MathNodeInputs
	{
		const char* m_Node;
		u32 m_InputCount;
		material::Vec4 m_Inputs[material::REMAP_ARGUMENT_COUNT];
	};

	// One row per MathNode; every node's result reaches a surface field. Absolute is first, so the test's parameter edit
	// (slot 0) changes its input.
	void BuildMathGraph(Fixture& fixture, const MathNodeInputs (&rows)[MATH_NODE_COUNT])
	{
		graph::NodeHandle nodes[MATH_NODE_COUNT];

		for (u32 i = 0; i < MATH_NODE_COUNT; ++i)
		{
			nodes[i] = fixture.AddNode(rows[i].m_Node);

			for (u32 input = 0; input < rows[i].m_InputCount; ++input)
			{
				const material::Vec4& value = rows[i].m_Inputs[input];
				fixture.SetInputDefault(nodes[i], input, value.x, value.y, value.z);
			}
		}

		auto node = [&](MathNode which)
		{
			return nodes[static_cast<u32>(which)];
		};

		auto combine = [&](MathNode x, MathNode y, MathNode z)
		{
			const graph::NodeHandle combined = fixture.AddNode("CombineXyz");
			fixture.AddLink(node(x), 0, combined, 0);
			fixture.AddLink(node(y), 0, combined, 1);
			fixture.AddLink(node(z), 0, combined, 2);

			return combined;
		};

		const graph::NodeHandle base = combine(MathNode::ABSOLUTE, MathNode::MAXIMUM, MathNode::SQUARE_ROOT);

		const graph::NodeHandle emission = combine(MathNode::FRACTION, MathNode::SMOOTH_STEP, MathNode::REMAP);

		const graph::NodeHandle normal = fixture.AddNode("CombineXyz");
		fixture.AddLink(node(MathNode::LENGTH), 0, normal, 0);
		const graph::NodeHandle surface =
			fixture.AddSurfaceAndOutput(base, node(MathNode::MINIMUM), node(MathNode::SINE), emission);

		fixture.AddLink(node(MathNode::COSINE), 0, surface, 3);
		fixture.AddLink(normal, 0, surface, 5);
		fixture.AddLink(node(MathNode::FLOOR), 0, surface, 6);
	}

	void BuildMathNegative(Fixture& fixture)
	{
		fixture.m_Name = "math_negative";
		const MathNodeInputs rows[MATH_NODE_COUNT] =
		{
			{
				.m_Node = "Absolute",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{ .x = -0.75f },
				},
			},
			{
				.m_Node = "Maximum",
				.m_InputCount = 2,
				.m_Inputs=
				{
					{ .x = -0.5f },
					{ .x = 0.25f },
				},
			},
			{
				.m_Node = "SquareRoot",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{ .x = -4.0f },
				},
			},
			{
				.m_Node = "Minimum",
				.m_InputCount = 2,
				.m_Inputs=
				{
					{ .x = -0.5f },
					{ .x = 0.25f },
				},
			},
			{
				.m_Node = "Sine",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{ .x = -1.0f },
				},
			},
			{
				.m_Node = "Cosine",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{ .x = -1.0f },
				},
			},
			{
				.m_Node = "Floor",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{ .x = -1.5f },
				},
			},
			{
				.m_Node = "Fraction",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{ .x = -1.25f },
				},
			},
			{
				.m_Node = "SmoothStep",
				.m_InputCount = 3,
				.m_Inputs=
				{
					{ .x = -0.5f },
					{ .x = -1.0f },
					{ .x = 1.0f },
				},
			},
			{
				.m_Node = "Remap",
				.m_InputCount = 5,
				.m_Inputs=
				{
					{ .x = -0.5f },
					{ .x = -1.0f },
					{ .x = 1.0f },
					{ .x = 0.0f },
					{ .x = 1.0f },
				},
			},
			{
				.m_Node = "Length",
				.m_InputCount = 1,
				.m_Inputs=
				{
					{
						.x = -3.0f,
						.y = 0.0f,
						.z = -4.0f,
					},
				},
			},
		};

		BuildMathGraph(fixture, rows);
	}

	// All inputs zero, so SmoothStep has equal edges and Remap an empty source range (its target range stays visible).
	void BuildMathZero(Fixture& fixture)
	{
		fixture.m_Name = "math_zero";
		const MathNodeInputs rows[MATH_NODE_COUNT] =
		{
			{
				.m_Node = "Absolute",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
			{
				.m_Node = "Maximum",
				.m_InputCount = 2,
				.m_Inputs = {},
			},
			{
				.m_Node = "SquareRoot",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
			{
				.m_Node = "Minimum",
				.m_InputCount = 2,
				.m_Inputs = {},
			},
			{
				.m_Node = "Sine",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
			{
				.m_Node = "Cosine",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
			{
				.m_Node = "Floor",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
			{
				.m_Node = "Fraction",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
			{
				.m_Node = "SmoothStep",
				.m_InputCount = 3,
				.m_Inputs=
				{
					{ .x = 0.0f },
					{ .x = 0.0f },
					{ .x = 0.0f },
				},
			},
			{
				.m_Node = "Remap",
				.m_InputCount = 5,
				.m_Inputs=
				{
					{ .x = 0.0f },
					{ .x = 0.0f },
					{ .x = 0.0f },
					{ .x = 0.25f },
					{ .x = 0.75f },
				},
			},
			{
				.m_Node = "Length",
				.m_InputCount = 1,
				.m_Inputs = {},
			},
		};

		BuildMathGraph(fixture, rows);
	}

	// Fixtures that sample a texture get a looser bound: the GPU filters with fixed-point weights (about 1/256 of a texel
	// step),
	// the interpreter with floats.
	constexpr f32 TOLERANCE_ABSOLUTE_TEXTURE = 6e-3f;

	// the absolute tolerance is the one CompareWithInterpreter was given
	bool IsClose(f32 gpu, f32 cpu, f32 absoluteTolerance)
	{
		return std::fabs(gpu - cpu) <= absoluteTolerance + TOLERANCE_RELATIVE * std::fabs(cpu);
	}

	struct Comparison
	{
		u32 m_MismatchCount = 0;
		f32 m_MaxError = 0.0f;
		f32 m_AbsoluteTolerance = TOLERANCE_ABSOLUTE; // set by CompareWithInterpreter
		u32 m_FirstPixel = 0;
		const char* m_FirstField = "";
	};

	void CompareField(Comparison& comparison, const char* field, f32 gpu, f32 cpu, u32 pixel, bool report)
	{
		const f32 error = std::fabs(gpu - cpu);

		if (!std::isfinite(gpu) || !std::isfinite(cpu))
		{
			++comparison.m_MismatchCount;

			return;
		}

		comparison.m_MaxError = std::fmax(comparison.m_MaxError, error);

		if (!IsClose(gpu, cpu, comparison.m_AbsoluteTolerance))
		{
			if (comparison.m_MismatchCount == 0 && report)
			{
				comparison.m_FirstPixel = pixel;
				comparison.m_FirstField = field;
				std::printf("    first mismatch: pixel %u field %s gpu %.6f cpu %.6f\n", pixel, field, gpu, cpu);
			}

			++comparison.m_MismatchCount;
		}
	}

	// What the dump pass shades the grid pixel (x, y) with.
	material::MaterialInputs MakeShadingInputs(u32 x, u32 y)
	{
		const render::DumpInputs dumpInputs = render::MakeDumpInputs(x, y, GRID_SIZE);
		material::MaterialInputs shading;
		shading.m_Uv =
		{
			.x = dumpInputs.m_Uv[0],
			.y = dumpInputs.m_Uv[1],
			.z = 0.0f,
			.w = 0.0f,
		};

		shading.m_Normal =
		{
			.x = dumpInputs.m_Normal[0],
			.y = dumpInputs.m_Normal[1],
			.z = dumpInputs.m_Normal[2],
			.w = 0.0f,
		};

		shading.m_Position =
		{
			.x = dumpInputs.m_Position[0],
			.y = dumpInputs.m_Position[1],
			.z = dumpInputs.m_Position[2],
			.w = 0.0f,
		};

		shading.m_ViewDirection =
		{
			.x = dumpInputs.m_View[0],
			.y = dumpInputs.m_View[1],
			.z = dumpInputs.m_View[2],
			.w = 0.0f,
		};

		return shading;
	}

	// Interprets every grid pixel on the CPU and compares with the GPU samples.
	Comparison CompareWithInterpreter
	(
		const material::IR& ir,
		const std::vector<f32>& gpuParameters,
		const std::vector<render::SurfaceSample>& gpu,
		const material::RGBA8Image* textures,
		f32 absoluteTolerance,
		bool report = true
	)
	{
		const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
		std::vector<material::Vec4> params(ir.m_Parameters.size());

		for (size_t i = 0; i < params.size(); ++i)
		{
			params[i] = material::ReadParameter(gpuParameters, places[i]);
		}

		Comparison c;
		c.m_AbsoluteTolerance = absoluteTolerance;
		std::vector<material::Vec4> values;

		for (u32 y = 0; y < GRID_SIZE; ++y)
		{
			for (u32 x = 0; x < GRID_SIZE; ++x)
			{
				material::MaterialInputs shading = MakeShadingInputs(x, y);
				shading.m_Textures = textures;
				material::MaterialSurface cpuSurface;
				material::Interpret(ir, shading, params, values, &cpuSurface);
				const render::SurfaceSample& gpuSample = gpu[y * GRID_SIZE + x];
				const u32 pixel = y * GRID_SIZE + x;
				CompareField(c, "base_color.r", gpuSample.m_BaseColor[0], cpuSurface.m_BaseColor.x, pixel, report);

				CompareField(c, "base_color.g", gpuSample.m_BaseColor[1], cpuSurface.m_BaseColor.y, pixel, report);

				CompareField(c, "base_color.b", gpuSample.m_BaseColor[2], cpuSurface.m_BaseColor.z, pixel, report);

				CompareField(c, "metalness", gpuSample.m_Metalness, cpuSurface.m_BaseMetalness, pixel, report);

				CompareField(c, "roughness", gpuSample.m_Roughness, cpuSurface.m_SpecularRoughness, pixel, report);

				CompareField(c, "ior", gpuSample.m_Ior, cpuSurface.m_SpecularIor, pixel, report);
				CompareField(c, "opacity", gpuSample.m_Opacity, cpuSurface.m_GeometryOpacity, pixel, report);

				CompareField(c, "emission.r", gpuSample.m_Emission[0], cpuSurface.m_EmissionColor.x, pixel, report);

				CompareField(c, "emission.g", gpuSample.m_Emission[1], cpuSurface.m_EmissionColor.y, pixel, report);

				CompareField(c, "emission.b", gpuSample.m_Emission[2], cpuSurface.m_EmissionColor.z, pixel, report);

				CompareField(c, "normal.x", gpuSample.m_Normal[0], cpuSurface.m_GeometryNormal.x, pixel, report);

				CompareField(c, "normal.y", gpuSample.m_Normal[1], cpuSurface.m_GeometryNormal.y, pixel, report);

				CompareField(c, "normal.z", gpuSample.m_Normal[2], cpuSurface.m_GeometryNormal.z, pixel, report);
			}
		}

		return c;
	}

	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system

	struct TestContext
	{
		render::Device* m_Device = nullptr;
		material::ShaderService* m_ShaderService = nullptr;
		render::ShaderBlobs m_Blobs;
		std::string m_OutputDirectory;
		u64 m_NextKey = 1;
		render::TextureHandle m_Texture; // bound to slot 0 of every program
		std::vector<u8> m_TexturePixels; // its 4 x 4 RGBA8 contents
		// the same image for the interpreter
		material::RGBA8Image m_CpuTextures[material::TEXTURE_SLOT_COUNT] = {};
		u32 m_FailureCount = 0;
	};

	void Check(TestContext& context, bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		context.m_FailureCount += ok ? 0u : 1u;
	}

	void RunFixture(TestContext& context, void (*build)(Fixture&), bool bakeDefaults)
	{
		Fixture fixture;
		build(fixture);
		std::printf
		(
			"%s (%s)\n",
			fixture.m_Name,
			bakeDefaults ? "defaults baked into constants" : "defaults as parameter slots"
		);

		const f32 absoluteTolerance = fixture.m_SamplesTexture ? TOLERANCE_ABSOLUTE_TEXTURE : TOLERANCE_ABSOLUTE;
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		const bool lowered = fixture.m_IsValid &&
			material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = bakeDefaults }, ir, diagnostics
			);

		Check(context, lowered, "lowered");

		if (!lowered)
		{
			for (const material::Diagnostic& d : diagnostics)
			{
				std::printf("    diagnostic: %s\n", d.m_Message.c_str());
			}

			return;
		}

		material::Optimize(ir);

		render::MaterialProgram program;
		core::AllocationTracker tracker
		{
			.m_Parent = core::HeapAllocator(),
			.m_Name = "material packing",
		};

		render::SubmitMaterial
		(
			program,
			*context.m_Device,
			*context.m_ShaderService,
			context.m_NextKey++,
			ir,
			true,
			core::TrackingAllocator(tracker)
		);

		Check(context, core::GetAllocationStats(tracker).m_AllocationCount >= 1, "material packing uses the allocator");

		Check(context, core::ReportLeaks(tracker, false) == 0, "material packing releases temporary allocations");

		render::SetMaterialTexture(program, 0, context.m_Texture);
		const render::MaterialProgramState state = render::WaitMaterial(program);
		Check(context, state == render::MaterialProgramState::READY, "compiled by DXC and pipelines created");

		if (state != render::MaterialProgramState::READY)
		{
			std::printf("    %s\n", program.m_Compile.m_Error.c_str());
			render::DestroyMaterial(program);

			return;
		}

		std::vector<render::SurfaceSample> gpu;
		const bool dumped = render::DumpSurface(program, GRID_SIZE, gpu);
		Check(context, dumped, "surface dump on the GPU");

		if (dumped)
		{
			const Comparison c =
				CompareWithInterpreter(ir, program.m_Compile.m_Parameters, gpu, context.m_CpuTextures, absoluteTolerance);

			std::printf
			(
				"    %u values compared per field set, max error %.2e\n",
				GRID_SIZE * GRID_SIZE,
				static_cast<double>(c.m_MaxError)
			);

			Check(context, c.m_MismatchCount == 0, "GPU equals the CPU interpreter");
		}

		// A value edit rewrites the parameter block only: no recompile, and the GPU follows the interpreter.
		if (!bakeDefaults && !ir.m_Parameters.empty())
		{
			material::Vec4 edited = ir.m_Parameters[0];
			edited.x += 0.25f;
			render::SetMaterialParameter(program, 0, edited);
			std::vector<render::SurfaceSample> after;
			const bool again = render::DumpSurface(program, GRID_SIZE, after);
			const bool isDumpedAgain = again && after.size() == GRID_SIZE * GRID_SIZE;
			Check(context, isDumpedAgain, "parameter edit surface dump");

			if (isDumpedAgain)
			{
				const Comparison c =
					CompareWithInterpreter(ir, program.m_Compile.m_Parameters, after, context.m_CpuTextures, absoluteTolerance);

				Check(context, c.m_MismatchCount == 0, "parameter edit without recompile matches the interpreter");

				// Negative control: against the unedited parameters the same GPU samples must differ, or the comparison
				// proves nothing.
				std::vector<f32> originalParameters(program.m_Compile.m_Parameters);
				originalParameters[0] = ir.m_Parameters[0].x;
				const Comparison control =
					CompareWithInterpreter(ir, originalParameters, after, context.m_CpuTextures, absoluteTolerance, false);

				Check(context, control.m_MismatchCount > 0, "negative control: the edit is visible against the old parameters");
			}
		}

		// The lit preview draws something other than the background.
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::MaterialPreview preview;

		if (render::CreateMaterialPreview(preview, *context.m_Device, context.m_Blobs, LIT_PREVIEW_SIZE, renderContext))
		{
			render::SetPreviewProgram(preview, &program);
			std::vector<u8> rgba;
			const bool drew = render::RenderPreview(preview, rgba);
			u32 coveredPixelCount = 0;

			for (size_t p = 0; p + 3 < rgba.size(); p += 4)
			{
				const int redOffset = std::abs(static_cast<int>(rgba[p]) - PREVIEW_BACKGROUND_RED);
				const int greenOffset = std::abs(static_cast<int>(rgba[p + 1]) - PREVIEW_BACKGROUND_GREEN);
				const bool isCovered = redOffset > PREVIEW_BACKGROUND_TOLERANCE || greenOffset > PREVIEW_BACKGROUND_TOLERANCE;
				coveredPixelCount += isCovered ? 1u : 0u;
			}

			// a surface whose geometry_opacity is nowhere above 0 is absent, so the background shows
			const bool isPresent = std::any_of
			(
				gpu.begin(),
				gpu.end(),
				[](const render::SurfaceSample& sample)
				{
					return sample.m_Opacity > 0.0f;
				}
			);

			const bool isCovering = coveredPixelCount > LIT_PREVIEW_SIZE * LIT_PREVIEW_SIZE / COVERED_PIXEL_DIVISOR;
			Check(context, drew && isCovering == isPresent, "the lit preview shows the sphere unless the surface is absent");

			if (!context.m_OutputDirectory.empty())
			{
				render::gputest::SavePNG
				(
					context.m_OutputDirectory + "/material_" + fixture.m_Name + (bakeDefaults ? "_baked" : "") + "_" +
						render::GetBackendName(*context.m_Device) + ".png",
					rgba,
					LIT_PREVIEW_SIZE,
					LIT_PREVIEW_SIZE
				);
			}

			render::DestroyMaterialPreview(preview);
		}
		else
		{
			Check(context, false, "preview created");
		}

		render::DestroyMaterial(program);
	}

	// ---- Random graphs ------------------------------------------------------------------------------------------------------

	constexpr u32 DEFAULT_RANDOM_GRAPH_COUNT = 16; // one shader compile for each
	// How the CPU's own result is probed for being decided by rounding: every parameter and input is moved by this fraction,
	// up or down at random, this many times. A number that moves is allowed to differ by a few times as much.
	constexpr f32 PROBE_FRACTION = 4e-6f;
	constexpr u32 PROBE_COUNT = 6;
	constexpr f32 PROBE_ALLOWANCE = 8.0f;
	// a number that may differ by more than this (relative above 1, absolute below) proves nothing and is left out
	constexpr f32 LARGEST_ALLOWED_ERROR = 0.01f;

	material::test::SurfaceNumbers NumbersOf(const render::SurfaceSample& sample)
	{
		return
		{
			sample.m_BaseColor[0],
			sample.m_BaseColor[1],
			sample.m_BaseColor[2],
			sample.m_Metalness,
			sample.m_Roughness,
			sample.m_Ior,
			sample.m_Opacity,
			sample.m_Emission[0],
			sample.m_Emission[1],
			sample.m_Emission[2],
			sample.m_Normal[0],
			sample.m_Normal[1],
			sample.m_Normal[2],
		};
	}

	material::Vec4 Nudge(material::Vec4 value, f32 fraction, engine::test::RandomSource& random)
	{
		const auto nudge = [&random, fraction](f32 number)
		{
			return number * (random.Below(2) == 0 ? 1.0f - fraction : 1.0f + fraction);
		};

		return
		{
			.x = nudge(value.x),
			.y = nudge(value.y),
			.z = nudge(value.z),
			.w = nudge(value.w),
		};
	}

	struct RandomComparison
	{
		u32 m_ComparedCount = 0;
		u32 m_SkippedCount = 0; // decided by rounding
		u32 m_WidenedCount = 0; // compared with more than the tolerance of the fixtures
		u32 m_MismatchCount = 0;
		f32 m_LargestAllowance = 0.0f; // of a compared number, relative above 1, absolute below
		f32 m_LargestDifference = 0.0f; // between the two finite values of a compared number
		f32 m_AllowedThere = 0.0f; // what that number was allowed to differ by
	};

	// Compares the GPU's numbers of one pixel with the interpreter's.
	void CompareRandomPixel
	(
		const material::IR& ir,
		const std::vector<material::Vec4>& parameters,
		const material::MaterialInputs& shading,
		const material::test::SurfaceNumbers& gpu,
		u32 pixel,
		engine::test::RandomSource& random,
		RandomComparison& comparison
	)
	{
		std::vector<material::Vec4> values;
		material::MaterialSurface surface;
		material::Interpret(ir, shading, parameters, values, &surface);
		const material::test::SurfaceNumbers cpu = material::test::NumbersOf(surface);
		material::test::SurfaceNumbers spread = {};
		// The sampler rounds to 1/256 of a texel, 1/1024 of the 4 texel wide picture. A nudge by a fraction does not move a
		// coordinate near 0, so a graph with a texture has the wider tolerance of the texture fixtures as well.
		constexpr f32 UV_FRACTION = 1.0f / 1024.0f;
		const bool hasTexture = std::find(ir.m_Op.begin(), ir.m_Op.end(), material::Op::TEXTURE) != ir.m_Op.end();
		const f32 absoluteTolerance = hasTexture ? TOLERANCE_ABSOLUTE_TEXTURE : TOLERANCE_ABSOLUTE;

		for (u32 probe = 0; probe < PROBE_COUNT; ++probe)
		{
			std::vector<material::Vec4> nudged(parameters);

			for (material::Vec4& parameter : nudged)
			{
				parameter = Nudge(parameter, PROBE_FRACTION, random);
			}

			material::MaterialInputs moved = shading;
			moved.m_Uv = Nudge(shading.m_Uv, hasTexture ? UV_FRACTION : PROBE_FRACTION, random);
			moved.m_Normal = Nudge(shading.m_Normal, PROBE_FRACTION, random);
			moved.m_Position = Nudge(shading.m_Position, PROBE_FRACTION, random);
			moved.m_ViewDirection = Nudge(shading.m_ViewDirection, PROBE_FRACTION, random);
			material::Interpret(ir, moved, nudged, values, &surface);
			const material::test::SurfaceNumbers probed = material::test::NumbersOf(surface);

			for (u32 number = 0; number < material::test::SURFACE_NUMBER_COUNT; ++number)
			{
				const f32 distance = std::fabs(probed[number] - cpu[number]);
				spread[number] = distance <= spread[number] ? spread[number] : distance; // a NaN stays
			}
		}

		for (u32 number = 0; number < material::test::SURFACE_NUMBER_COUNT; ++number)
		{
			const f32 allowance = PROBE_ALLOWANCE * spread[number];
			const bool isDecidedByRounding = !(allowance <= LARGEST_ALLOWED_ERROR * std::max(1.0f, std::fabs(cpu[number])));

			if (isDecidedByRounding && std::isfinite(cpu[number]))
			{
				++comparison.m_SkippedCount;

				continue;
			}

			++comparison.m_ComparedCount;

			if (std::isfinite(cpu[number]))
			{
				const f32 relativeAllowance = allowance / std::max(1.0f, std::fabs(cpu[number]));
				comparison.m_LargestAllowance = std::max(comparison.m_LargestAllowance, relativeAllowance);
				const f32 difference = std::fabs(gpu[number] - cpu[number]);

				if (difference > comparison.m_LargestDifference)
				{
					comparison.m_LargestDifference = difference;
					comparison.m_AllowedThere = absoluteTolerance + allowance + TOLERANCE_RELATIVE * std::fabs(cpu[number]);
				}
			}

			comparison.m_WidenedCount += allowance > absoluteTolerance ? 1u : 0u;
			const bool isWithinAllowance = IsClose(gpu[number], cpu[number], absoluteTolerance + allowance);
			const bool isSame = std::isfinite(cpu[number]) ? isWithinAllowance : !std::isfinite(gpu[number]);

			if (!isSame)
			{
				if (comparison.m_MismatchCount == 0)
				{
					const f64 gpuNumber = gpu[number];
					const f64 cpuNumber = cpu[number];
					std::printf
					(
						"    pixel %u %s: gpu %.7g cpu %.7g\n",
						pixel,
						material::test::SURFACE_NUMBER_NAMES[number],
						gpuNumber,
						cpuNumber
					);
				}

				++comparison.m_MismatchCount;
			}
		}
	}

	// One graph through the shader service and the dump pass. False when there is nothing to compare: the graph does not lower,
	// or holds a constant no shader text can hold.
	bool RunRandomMaterial(TestContext& context, u32 seed, bool bakeDefaults, RandomComparison& total)
	{
		engine::test::RandomSource random = engine::test::MakeRandomSource(seed);
		const material::MaterialDescription description = material::test::MakeRandomDescription(Catalog(), random);
		graph::Graph graph = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults defaults;
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		bool isUsable = material::BuildGraph(description, Catalog(), graph, defaults) == graph::Error::NONE &&
			material::Lower(graph, Catalog(), defaults, { .m_BakeDefaults = bakeDefaults }, ir, diagnostics);

		graph::DestroyGraph(graph);

		if (isUsable)
		{
			material::Optimize(ir);
			isUsable = material::CheckFiniteConstants(ir, diagnostics);
		}

		if (!isUsable)
		{
			return false;
		}

		render::MaterialProgram program;
		render::SubmitMaterial(program, *context.m_Device, *context.m_ShaderService, context.m_NextKey++, ir, true);

		for (u32 slot = 0; slot < material::TEXTURE_SLOT_COUNT; ++slot)
		{
			render::SetMaterialTexture(program, slot, context.m_Texture);
		}

		material::RGBA8Image textures[material::TEXTURE_SLOT_COUNT];
		std::fill(std::begin(textures), std::end(textures), context.m_CpuTextures[0]);
		std::vector<render::SurfaceSample> gpu;
		const bool isReady = render::WaitMaterial(program) == render::MaterialProgramState::READY;
		const bool isDumped = isReady && render::DumpSurface(program, GRID_SIZE, gpu);
		RandomComparison comparison;

		if (isDumped)
		{
			const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
			std::vector<material::Vec4> parameters(ir.m_Parameters.size());

			for (std::size_t i = 0; i < parameters.size(); ++i)
			{
				parameters[i] = material::ReadParameter(program.m_Compile.m_Parameters, places[i]);
			}

			for (u32 pixel = 0; pixel < GRID_SIZE * GRID_SIZE; ++pixel)
			{
				material::MaterialInputs shading = MakeShadingInputs(pixel % GRID_SIZE, pixel / GRID_SIZE);
				shading.m_Textures = textures;
				CompareRandomPixel(ir, parameters, shading, NumbersOf(gpu[pixel]), pixel, random, comparison);
			}
		}

		if (!isDumped || comparison.m_MismatchCount > 0)
		{
			std::printf
			(
				"  random graph %u (%s): %s, %u of %u numbers differ  FAIL\n",
				seed,
				bakeDefaults ? "baked" : "live",
				isDumped ? "drawn" : (isReady ? "not drawn" : program.m_Compile.m_Error.c_str()),
				comparison.m_MismatchCount,
				comparison.m_ComparedCount
			);

			std::printf("%s\n", material::EmitHLSL(ir, {}).c_str());
			++context.m_FailureCount;
		}

		total.m_ComparedCount += comparison.m_ComparedCount;
		total.m_SkippedCount += comparison.m_SkippedCount;
		total.m_WidenedCount += comparison.m_WidenedCount;
		total.m_MismatchCount += comparison.m_MismatchCount;
		total.m_LargestAllowance = std::max(total.m_LargestAllowance, comparison.m_LargestAllowance);

		if (comparison.m_LargestDifference > total.m_LargestDifference)
		{
			total.m_LargestDifference = comparison.m_LargestDifference;
			total.m_AllowedThere = comparison.m_AllowedThere;
		}

		render::DestroyMaterial(program);

		return true;
	}

	void RunRandomMaterials(TestContext& context, u32 firstSeed, u32 count)
	{
		std::printf("random graphs %u to %u\n", firstSeed, firstSeed + count - 1);
		RandomComparison total;
		u32 comparedGraphCount = 0;

		for (u32 seed = firstSeed; seed < firstSeed + count; ++seed)
		{
			const bool isLiveCompared = RunRandomMaterial(context, seed, false, total);
			const bool isBakedCompared = RunRandomMaterial(context, seed, true, total);
			comparedGraphCount += isLiveCompared || isBakedCompared ? 1u : 0u;
		}

		std::printf
		(
			"    %u of %u graphs drawn, %u numbers compared (%u with a widened tolerance), %u left out (rounding decides them)\n",
			comparedGraphCount,
			count,
			total.m_ComparedCount,
			total.m_WidenedCount,
			total.m_SkippedCount
		);

		const f64 largestAllowance = total.m_LargestAllowance;
		std::printf("    largest widening of a tolerance: %.3g\n", largestAllowance);
		const f64 largestDifference = total.m_LargestDifference;
		const f64 allowedThere = total.m_AllowedThere;
		std::printf("    largest difference: %.3g, allowed there: %.3g\n", largestDifference, allowedThere);
		Check(context, total.m_ComparedCount > total.m_SkippedCount, "most numbers of the random graphs can be compared");
		Check(context, total.m_MismatchCount == 0, "the GPU draws random graphs as the interpreter computes them");
	}

	// Texture slots: the generated text of the orange fixture, with EvaluateMaterial renamed and wrapped so that the base
	// colour comes from prism_texture(0, uv). A 2 x 2 texture (red, green, blue, yellow) with the material's linear / repeat
	// sampler is bound to slot 0; the dump pass must return the bilinear sample the CPU computes. This checks the texture
	// binding (set 2) on every backend.
	void RunTextureSlot(TestContext& context)
	{
		std::printf("texture slot 0 (hand-written wrapper around the orange fixture)\n");
		Fixture fixture;
		BuildOrangeMetal(fixture);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;

		if (!fixture.m_IsValid ||
			!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
		{
			Check(context, false, "lowered");

			return;
		}

		material::Optimize(ir);
		std::string hlsl = material::EmitHLSL(ir, { .m_HasSwatchEntry = false });
		const std::string marker = "MaterialSurface EvaluateMaterial(MaterialInputs input)";
		const size_t markerOffset = hlsl.find(marker);
		Check(context, markerOffset != std::string::npos, "found EvaluateMaterial in the generated text");

		if (markerOffset == std::string::npos)
		{
			return;
		}

		hlsl.replace(markerOffset, marker.size(), "MaterialSurface EvaluateMaterialConstants(MaterialInputs input)");

		hlsl += "\nMaterialSurface EvaluateMaterial(MaterialInputs input)\n{\n"
				"    MaterialSurface s = EvaluateMaterialConstants(input);\n"
				"    s.base_color = prism_texture(0, input.uv).rgb;\n"
				"    return s;\n}\n";
		render::MaterialProgram program;
		render::SubmitMaterialHLSL
		(
			program,
			*context.m_Device,
			*context.m_ShaderService,
			context.m_NextKey++,
			hlsl,
			ir.m_Parameters,
			material::PlaceParameters(ir),
			render::AlphaMode::OPAQUE_SURFACE,
			true
		);

		const render::MaterialProgramState state = render::WaitMaterial(program);
		Check(context, state == render::MaterialProgramState::READY, "compiled with the texture declarations");

		if (state != render::MaterialProgramState::READY)
		{
			std::printf("    %s\n", program.m_Compile.m_Error.c_str());
			render::DestroyMaterial(program);

			return;
		}

		const u8 texels[2 * 2 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255,
			0, 0, 255, 255, 255, 255, 0, 255 };

		const render::TextureHandle texture = render::CreateTexture
		(
			*context.m_Device,
			{
				.m_DebugName = "TestTexture",
				.m_Width = 2,
				.m_Height = 2,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);

		bool uploaded = false;

		if (render::BeginFrame(*context.m_Device))
		{
			uploaded = render::UploadToTexture(*context.m_Device, texture, texels, 2, 2);
			render::EndFrame(*context.m_Device, {}, nullptr);
		}

		Check(context, uploaded, "texture uploaded through the ring");
		render::SetMaterialTexture(program, 0, texture);
		std::vector<render::SurfaceSample> gpu;
		Check(context, render::DumpSurface(program, GRID_SIZE, gpu), "surface dump with the texture bound");
		f32 worst = 0.0f;

		for (u32 y = 0; y < GRID_SIZE && gpu.size() == GRID_SIZE * GRID_SIZE; ++y)
		{
			for (u32 x = 0; x < GRID_SIZE; ++x)
			{
				const render::DumpInputs in = render::MakeDumpInputs(x, y, GRID_SIZE);
				// Bilinear, repeat: texel centres at 0.25 and 0.75 of the 2 x 2 texture.
				const f32 tu = in.m_Uv[0] * 2.0f - 0.5f;
				const f32 tv = in.m_Uv[1] * 2.0f - 0.5f;
				const f32 iu = std::floor(tu);
				const f32 iv = std::floor(tv);
				const f32 fu = tu - iu;
				const f32 fv = tv - iv;
				f32 expected[3] = {};

				for (u32 corner = 0; corner < 4; ++corner)
				{
					const u32 cx = static_cast<u32>(static_cast<int>(iu) + static_cast<int>(corner & 1) + 2) % 2;
					const u32 cy = static_cast<u32>(static_cast<int>(iv) + static_cast<int>(corner >> 1) + 2) % 2;
					const f32 weight = ((corner & 1) ? fu : 1.0f - fu) * ((corner >> 1) ? fv : 1.0f - fv);

					for (u32 c = 0; c < 3; ++c)
					{
						expected[c] += weight * static_cast<f32>(texels[(cy * 2 + cx) * 4 + c]) / 255.0f;
					}
				}

				for (u32 c = 0; c < 3; ++c)
				{
					worst = std::fmax(worst, std::fabs(expected[c] - gpu[y * GRID_SIZE + x].m_BaseColor[c]));
				}
			}
		}

		std::printf("    max difference to the CPU bilinear sample %.4f\n", static_cast<double>(worst));

		Check
		(
			context,
			gpu.size() == GRID_SIZE * GRID_SIZE && worst < 0.01f,
			"GPU texture sample equals the CPU bilinear sample"
		);

		render::DestroyTexture(*context.m_Device, texture);
		render::DestroyMaterial(program);
	}

	// The editor feed (SyncMaterial): what editor::MaterialResult publishes - a version, the HLSL text with the swatch
	// entry and the parameter block - drives the preview. A new version recompiles while the old pipeline keeps drawing,
	// the same version with other values rewrites the parameter block only (no compile), a broken text fails and the last
	// good result stays.
	void RunEditorFeed(TestContext& context)
	{
		std::printf("editor feed (SyncMaterial)\n");
		Fixture fixture;
		BuildOrangeMetal(fixture);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;

		if (!fixture.m_IsValid ||
			!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
		{
			Check(context, false, "lowered");

			return;
		}

		material::Optimize(ir);
		// with the swatch entry, as the editor publishes it
		const std::string hlsl = material::EmitHLSL(ir);

		std::vector<f32> params;

		for (const material::Vec4& p : ir.m_Parameters)
		{
			params.insert(params.end(), { p.x, p.y, p.z, p.w });
		}

		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::MaterialPreview preview;

		if (!render::CreateMaterialPreview(preview, *context.m_Device, context.m_Blobs, 128, renderContext))
		{
			Check(context, false, "preview created");

			return;
		}

		const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
		render::MaterialProgram program;
		render::MaterialFeed feed;
		const auto renderCenterPixel = [&]()
		{
			std::vector<u8> rgba;
			const bool isRendered = render::RenderPreview(preview, rgba); // the result and the size are checked
			const size_t at = (64 * 128 + 64) * 4;

			const bool hasCenterPixel = rgba.size() >= at + 3;

			if (!isRendered || !hasCenterPixel)
			{
				Check(context, false, "the preview renders a picture with a centre pixel");

				return std::array<int, 3>{ -1, -1, -1 };
			}

			return std::array<int, 3>{ rgba[at], rgba[at + 1], rgba[at + 2] };
		};

		constexpr u64 KEY = 900;
		render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			1,
			hlsl,
			params,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		material::WaitIdle(*context.m_ShaderService);
		Check
		(
			context,
			render::SyncMaterial
			(
				program,
				feed,
				*context.m_Device,
				*context.m_ShaderService,
				KEY,
				1,
				hlsl,
				params,
				places,
				render::AlphaMode::OPAQUE_SURFACE
			) == render::MaterialProgramState::READY,
			"version 1 compiled and ready"
		);

		render::SetPreviewProgram(preview, &program);
		const std::array<int, 3> firstPicture = renderCenterPixel();
		const u32 compiledBefore = material::Stats(*context.m_ShaderService).m_Compiled;

		std::vector<f32> edited = params;

		for (f32& v : edited)
		{
			v = 0.15f;
		}

		render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			1,
			hlsl,
			edited,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		const std::array<int, 3> second = renderCenterPixel();
		Check(context, second != firstPicture, "same version, other values: the picture changes");
		Check
		(
			context,
			material::Stats(*context.m_ShaderService).m_Compiled == compiledBefore,
			"same version: no compile started"
		);

		render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			2,
			"this is not hlsl",
			edited,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		material::WaitIdle(*context.m_ShaderService);
		const render::MaterialProgramState failedState = render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			2,
			"this is not hlsl",
			edited,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		Check
		(
			context,
			failedState == render::MaterialProgramState::FAILED && !program.m_Compile.m_Error.empty(),
			"a broken text fails with the compiler's message"
		);

		Check(context, renderCenterPixel() == second, "the last good pipeline keeps drawing after the failure");

		render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			3,
			hlsl,
			params,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		material::WaitIdle(*context.m_ShaderService);
		Check
		(
			context,
			render::SyncMaterial
			(
				program,
				feed,
				*context.m_Device,
				*context.m_ShaderService,
				KEY,
				3,
				hlsl,
				params,
				places,
				render::AlphaMode::OPAQUE_SURFACE
			) == render::MaterialProgramState::READY,
			"version 3 recovers"
		);

		Check(context, renderCenterPixel() == firstPicture, "and draws the original picture again");
		render::DestroyMaterialPreview(preview);
		render::DestroyMaterial(program);
	}

	// The emission of Examples/03_EmissiveEnergyCore.mtlx, every channel above 1: the preview shows cyan, not white.
	void RunBrightEmission(TestContext& context)
	{
		std::printf("emission above 1 keeps its colour\n");
		Fixture fixture;
		const graph::NodeHandle base = fixture.AddNode("RGB");
		fixture.SetInputDefault(base, 0, 0.02f, 0.02f, 0.02f);
		const graph::NodeHandle metal = fixture.AddNode("Value");
		fixture.SetInputDefault(metal, 0, 0.8f);
		const graph::NodeHandle rough = fixture.AddNode("Value");
		fixture.SetInputDefault(rough, 0, 0.5f);
		const graph::NodeHandle emission = fixture.AddNode("RGB");
		fixture.SetInputDefault(emission, 0, 1.2f, 4.5f, 6.0f);
		fixture.AddSurfaceAndOutput(base, metal, rough, emission);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;

		if (!fixture.m_IsValid ||
			!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
		{
			Check(context, false, "lowered");

			return;
		}

		material::Optimize(ir);
		const std::string hlsl = material::EmitHLSL(ir);
		std::vector<f32> params;

		for (const material::Vec4& p : ir.m_Parameters)
		{
			params.insert(params.end(), { p.x, p.y, p.z, p.w });
		}

		const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
		constexpr u64 KEY = 901;
		constexpr u32 SIZE = 64;
		constexpr int MIN_DIFFERENCE = 60; // of 255, between neighbouring channels; 121, 224 and 255 without other light
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::MaterialPreview preview;
		render::MaterialProgram program;
		render::MaterialFeed feed;

		if (!render::CreateMaterialPreview(preview, *context.m_Device, context.m_Blobs, SIZE, renderContext))
		{
			Check(context, false, "preview created");

			return;
		}

		render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			1,
			hlsl,
			params,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		material::WaitIdle(*context.m_ShaderService);
		render::SyncMaterial
		(
			program,
			feed,
			*context.m_Device,
			*context.m_ShaderService,
			KEY,
			1,
			hlsl,
			params,
			places,
			render::AlphaMode::OPAQUE_SURFACE
		);

		render::SetPreviewProgram(preview, &program);
		std::vector<u8> rgba;
		const bool isRendered = render::RenderPreview(preview, rgba);
		constexpr size_t CENTER = (SIZE / 2 * SIZE + SIZE / 2) * 4;
		const bool hasCenter = rgba.size() > CENTER + 2;
		Check(context, isRendered, "the preview renders");

		if (hasCenter)
		{
			std::printf("  centre %d %d %d\n", rgba[CENTER], rgba[CENTER + 1], rgba[CENTER + 2]);
			Check(context, rgba[CENTER + 2] == 255, "blue, the strongest channel, is at full brightness");
			Check(context, rgba[CENTER] + MIN_DIFFERENCE < rgba[CENTER + 1], "red stays below green");
			Check(context, rgba[CENTER + 1] < rgba[CENTER + 2], "green stays below blue");
		}

		render::DestroyMaterialPreview(preview);
		render::DestroyMaterial(program);
	}

	// The whole editor-side object: EditorPreview creates its own device, compiles the published material, renders when
	// something changed and fills an SDL_Texture of a software renderer (a surface, no window). Same inputs twice render
	// once; new values render again.
	void RunEditorPreview(TestContext& context)
	{
		std::printf("editor preview object (UpdateEditorPreview)\n");
		Fixture fixture;
		BuildOrangeMetal(fixture);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;

		if (!fixture.m_IsValid ||
			!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
		{
			Check(context, false, "lowered");

			return;
		}

		material::Optimize(ir);
		const std::string hlsl = material::EmitHLSL(ir);
		std::vector<f32> params;

		for (const material::Vec4& p : ir.m_Parameters)
		{
			params.insert(params.end(), { p.x, p.y, p.z, p.w });
		}

		SDL_Surface* surface = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
		SDL_Renderer* renderer = surface ? SDL_CreateSoftwareRenderer(surface) : nullptr;
		Check(context, renderer != nullptr, "software renderer on a surface (no window)");

		if (renderer == nullptr)
		{
			return;
		}

		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		render::EditorPreview preview;
		preview.m_Context = { .m_Jobs = &jobSystem };
		const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
		render::EditorPreviewInput input =
		{
			.m_Version = 1,
			.m_Hlsl = &hlsl,
			.m_Parameters = &params,
			.m_ParameterPlaces = &places,
		};

		SDL_Texture* texture = nullptr;

		// The compile runs in the background: poll until the deadline, so a loaded machine or an empty DXC cache has time.
		const u64 deadline = SDL_GetTicks() + PREVIEW_COMPILE_DEADLINE_MILLISECONDS;

		while (texture == nullptr && SDL_GetTicks() < deadline)
		{
			texture = render::UpdateEditorPreview(preview, renderer, input);
			SDL_Delay(PREVIEW_POLL_MILLISECONDS);
		}

		Check(context, texture != nullptr, "a texture appears once the first compile is done");

		if (texture != nullptr)
		{
			float width = 0.0f;
			float height = 0.0f;
			SDL_GetTextureSize(texture, &width, &height);
			Check
			(
				context,
				width == static_cast<float>(render::EDITOR_PREVIEW_SIZE) &&
				height == static_cast<float>(render::EDITOR_PREVIEW_SIZE),
				"texture has the preview size"
			);

			const u32 renders = preview.m_RenderCount;

			for (int i = 0; i < 5; ++i)
			{
				render::UpdateEditorPreview(preview, renderer, input);
			}

			Check(context, preview.m_RenderCount == renders, "unchanged inputs do not render again");

			std::vector<f32> edited = params;

			for (f32& v : edited)
			{
				v = 0.3f;
			}

			input.m_Parameters = &edited;
			render::UpdateEditorPreview(preview, renderer, input);
			Check(context, preview.m_RenderCount == renders + 1, "changed values render once");
			input.m_Yaw = 0.5f;
			render::UpdateEditorPreview(preview, renderer, input);
			Check(context, preview.m_RenderCount == renders + 2, "a rotated view renders once");
			input.m_Camera.m_PanUp = 0.1f;
			render::UpdateEditorPreview(preview, renderer, input);
			render::UpdateEditorPreview(preview, renderer, input);
			Check(context, preview.m_RenderCount == renders + 3, "a moved camera renders once");

			// A new size: the frame that makes the new texture has already recorded a draw of the old one.
			input.m_TargetWidth = PREVIEW_RESIZE_WIDTH;
			input.m_TargetHeight = PREVIEW_RESIZE_HEIGHT;
			SDL_Texture* const oldTexture = preview.m_Texture;

			for (u32 i = 0; i < PREVIEW_RESIZE_FRAME_COUNT && preview.m_Texture == oldTexture; ++i)
			{
				render::UpdateEditorPreview(preview, renderer, input);
			}

			Check(context, preview.m_Width == PREVIEW_RESIZE_WIDTH, "the picture takes the new size");
			Check(context, preview.m_RetiredTexture == oldTexture, "the old texture lives until the next frame");
			render::UpdateEditorPreview(preview, renderer, input);
			Check(context, preview.m_RetiredTexture == nullptr, "then it is released");
		}

		render::DestroyEditorPreview(preview);
		SDL_DestroyRenderer(renderer);
		SDL_DestroySurface(surface);
	}

	// The lighting of the viewer tests: a small bake of the procedural sky.
	render::BakedIBL BuildViewerEnvironment()
	{
		render::EnvironmentCube cube;
		render::RenderSkyToCube({}, 64, cube);
		render::BakedIBL ibl;
		render::BuildIBL
		(
			cube,
			{
				.m_SpecularSize = 32,
				.m_SpecularMipCount = 4,
				.m_SpecularSampleCount = 32,
				.m_LutSize = 32,
				.m_BrdfLutSampleCount = 32,
			},
			ibl
		);

		return ibl;
	}

	// Negates the x column of a transform: the instance is mirrored in its own space.
	core::Affine MirrorInLocalX(core::Affine world)
	{
		world.m_Values[0] = -world.m_Values[0];
		world.m_Values[4] = -world.m_Values[4];
		world.m_Values[8] = -world.m_Values[8];

		return world;
	}

	// The model turned inside out: every triangle wound the other way and every normal inward, so what is seen from outside are
	// the backs. With two sides it looks like the original.
	render::ModelAsset TurnInsideOut(const render::ModelAsset& original)
	{
		render::ModelAsset turned = original;

		for (render::ModelPrimitive& primitive : turned.m_Primitives)
		{
			for (render::Vertex& vertex : primitive.m_Mesh.m_Vertices)
			{
				for (f32& component : vertex.m_Normal)
				{
					component = -component;
				}
			}

			for (size_t corner = 0; corner + 2 < primitive.m_Mesh.m_Indices.size(); corner += 3)
			{
				std::swap(primitive.m_Mesh.m_Indices[corner + 1], primitive.m_Mesh.m_Indices[corner + 2]);
			}
		}

		for (render::ModelMaterial& material : turned.m_Materials)
		{
			material.m_IsDoubleSided = true;
		}

		return turned;
	}

	// A graph material on a part with two sides: its back is drawn too, lit as the side that faces the camera, also when the
	// instance is mirrored.
	void CheckGraphMaterialOnBothSides(TestContext& context, render::ModelViewer& viewer)
	{
		constexpr f64 MAX_MEAN_DIFFERENCE = 1.0; // of 255, as for the mirrored spheres
		const render::ViewerCamera view;
		const render::ModelAsset original = render::MakeMaterialGridModel(1, 1);
		const render::ModelAsset turned = TurnInsideOut(original);
		std::vector<core::Affine> mirroredWorlds;

		for (const render::ModelInstance& instance : original.m_Instances)
		{
			mirroredWorlds.push_back(MirrorInLocalX(instance.m_WorldFromLocal));
		}

		for (const bool isMirrored : { false, true })
		{
			std::vector<u8> images[2];
			const render::ModelAsset* const models[2] = { &original, &turned };

			for (u32 side = 0; side < 2; ++side)
			{
				Check(context, render::ViewerSetModel(viewer, *models[side]), "model uploaded");

				if (isMirrored)
				{
					render::ViewerSetInstanceTransforms(viewer, mirroredWorlds, {});
				}

				Check(context, render::ViewerRender(viewer, view, &images[side]), "renders");
			}

			const render::gputest::PictureDifference difference = render::gputest::ComparePictures(images[0], images[1], 8);
			std::printf("    fronts and backs differ by %.3f on average\n", difference.m_Mean);
			Check
			(
				context,
				images[0].size() == images[1].size() && difference.m_Mean < MAX_MEAN_DIFFERENCE,
				isMirrored ? "the backs of a mirrored part look like its fronts" : "the backs look like the fronts"
			);
		}
	}

	// A compiled material graph in the PBR model viewer: the same grid is drawn with its own glTF-style materials and with the
	// graph material (orange metal), both lit by the procedural sky. The graph picture must differ from the own-materials
	// one, be lit (not black), and a parameter edit must change it without a recompile. Saves the graph picture for the
	// docs.
	void RunViewerGraph(TestContext& context)
	{
		std::printf("material graph in the PBR viewer\n");
		Fixture fixture;
		BuildOrangeMetal(fixture);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;

		if (!fixture.m_IsValid ||
			!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
		{
			Check(context, false, "lowered");

			return;
		}

		material::Optimize(ir);
		char shaderDir[512];
		render::DefaultShaderDirectory(shaderDir, sizeof shaderDir);
		constexpr u32 SIZE = 128;
		core::AllocationTracker tracker
		{
			.m_Parent = core::HeapAllocator(),
			.m_Name = "model viewer",
		};

		const core::Allocator allocator = core::TrackingAllocator(tracker);
		render::ModelViewer viewer;

		if (!render::CreateModelViewer(viewer, *context.m_Device, SIZE, SIZE, shaderDir, allocator))
		{
			Check(context, false, "viewer created (pbr shaders compiled?)");

			return;
		}

		Check(context, core::GetAllocationStats(tracker).m_LiveCount > 0, "viewer light table tracked");

		Check(context, viewer.m_Lights.m_Pool.m_Slots.m_Allocator.m_Context == &tracker, "viewer allocator passed");

		const render::BakedIBL ibl = BuildViewerEnvironment();
		const render::ModelAsset grid = render::MakeMaterialGridModel(3, 3);
		Check
		(
			context,
			render::ViewerSetModel(viewer, grid) && render::ViewerSetEnvironment(viewer, ibl),
			"model and environment uploaded"
		);

		render::ViewerCamera view;
		std::vector<u8> ownMaterialsImage;
		std::vector<u8> graphMaterialImage;
		std::vector<u8> edited;
		Check(context, render::ViewerRender(viewer, view, &ownMaterialsImage), "renders with the model's own materials");

		// This model casts no shadow and has nothing blended: one camera push; the instance transforms are in the viewer's
		// instance buffer. Every sphere of the grid has its own material, so each is a batch of one instance.
		constexpr u64 VIEW_CONSTANT_BYTES = 128; // ViewConstantsVertex of Shaders/PBR.hlsl
		const u64 instances = grid.m_Instances.size();
		Check
		(
			context,
			viewer.m_FrameCost.m_DrawCalls == instances + 1,
			"one draw per material batch and one for the background"
		);

		Check
		(
			context,
			viewer.m_FrameCost.m_VertexUniformBytes == VIEW_CONSTANT_BYTES,
			"the camera's constants are pushed once, and no transform is pushed per draw"
		);

		render::ViewerSetGraphMaterial
		(
			viewer,
			*context.m_ShaderService,
			4242,
			material::EmitHLSL(ir, { .m_HasSwatchEntry = false }),
			ir.m_Parameters,
			material::PlaceParameters(ir),
			render::AlphaMode::OPAQUE_SURFACE
		);

		const render::MaterialProgramState state = render::ViewerWaitGraphMaterial(viewer);
		Check
		(
			context,
			state == render::MaterialProgramState::READY,
			("graph material compiled: " + viewer.m_GraphCompile.m_Error).c_str()
		);

		render::ViewerUseGraphMaterial(viewer, true);
		Check(context, render::ViewerRender(viewer, view, &graphMaterialImage), "renders with the graph material");

		// Only the colour channels count: alpha is 255 everywhere and would hide a black picture.
		constexpr size_t BYTES_PER_PIXEL = 4;
		constexpr size_t COLOUR_CHANNEL_COUNT = 3;
		constexpr u64 MINIMUM_MEAN_BRIGHTNESS = 20; // of 255 per colour channel
		u64 difference = 0;
		u64 brightness = 0;
		const size_t pixelCount = std::min(ownMaterialsImage.size(), graphMaterialImage.size()) / BYTES_PER_PIXEL;

		for (size_t pixel = 0; pixel < pixelCount; ++pixel)
		{
			for (size_t channel = 0; channel < COLOUR_CHANNEL_COUNT; ++channel)
			{
				const size_t at = pixel * BYTES_PER_PIXEL + channel;
				difference += static_cast<u64>
				(
					std::abs(static_cast<int>(ownMaterialsImage[at]) - static_cast<int>(graphMaterialImage[at]))
				);

				brightness += graphMaterialImage[at];
			}
		}

		const u64 colourChannelCount = static_cast<u64>(pixelCount) * COLOUR_CHANNEL_COUNT;
		Check(context, pixelCount > 0, "both pictures have pixels");

		Check(context, difference > colourChannelCount, "the graph picture differs from the model's own materials");

		Check(context, brightness > colourChannelCount * MINIMUM_MEAN_BRIGHTNESS, "and is lit by the environment");

		// A value edit: every parameter slot to 0.3 changes the picture; the pipeline stays (no recompile).
		for (u32 slot = 0; slot < ir.m_Parameters.size(); ++slot)
		{
			render::SetMaterialCompileParameter
			(
				viewer.m_GraphCompile,
				slot,
				{
					.x = 0.3f,
					.y = 0.3f,
					.z = 0.3f,
					.w = 0.3f,
				}
			);
		}

		const u64 hashBefore = viewer.m_GraphPipelines.m_BlobHash;
		Check(context, render::ViewerRender(viewer, view, &edited), "renders after a parameter edit");
		Check(context, viewer.m_GraphPipelines.m_BlobHash == hashBefore, "the edit did not recompile");

		Check(context, edited != graphMaterialImage, "the edit changed the picture");

		// A graph texture binds to its slot (the editor feeds slots from the loaded model's images); a slot past the last
		// is refused.
		const u8 texels[2 * 2 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255,
			0, 0, 255, 255, 255, 255, 0, 255 };

		Check(context, render::ViewerSetGraphTexture(viewer, 0, texels, 2, 2), "a graph texture binds to slot 0");

		Check
		(
			context,
			!render::ViewerSetGraphTexture(viewer, render::MATERIAL_TEXTURE_SLOT_COUNT, texels, 2, 2),
			"a slot past the last is refused"
		);

		Check(context, render::ViewerSetGraphTexture(viewer, 1, texels, 2, 2, true), "an sRGB graph texture binds to slot 1");

		render::ViewerClearGraphTexture(viewer, 1);

		Check(context, core::IsNullHandle(viewer.m_GraphTextures[1]), "a cleared graph texture slot holds no texture");

		// Every sphere mirrored in place: the graph material still shows their front faces.
		std::vector<core::Affine> mirroredWorlds;

		for (const render::ModelInstance& instance : grid.m_Instances)
		{
			mirroredWorlds.push_back(MirrorInLocalX(instance.m_WorldFromLocal));
		}

		render::ViewerSetInstanceTransforms(viewer, mirroredWorlds, {});
		std::vector<u8> mirroredImage;
		Check(context, render::ViewerRender(viewer, view, &mirroredImage), "renders the mirrored spheres");
		const render::gputest::PictureDifference mirroredDifference =
			render::gputest::ComparePictures(edited, mirroredImage, 8);

		std::printf("    mirrored graph spheres differ by %.3f on average\n", mirroredDifference.m_Mean);

		Check
		(
			context,
			mirroredImage.size() == edited.size() && mirroredDifference.m_Mean < 1.0,
			"mirrored spheres look like the spheres"
		);

		CheckGraphMaterialOnBothSides(context, viewer);

		render::DestroyModelViewer(viewer);
		Check(context, core::GetAllocationStats(tracker).m_LiveCount == 0, "viewer light table freed");
	}

	// A fine checker far smaller than a pixel looks like its mean grey: the image of a graph material has mip levels.
	void CheckGraphImageIsFiltered(TestContext& context, render::ModelViewer& viewer, const render::ModelAsset& model)
	{
		constexpr u32 IMAGE_SIZE = 1024;
		constexpr u8 MEAN_GREY = 128;
		std::vector<u8> checker(static_cast<size_t>(IMAGE_SIZE) * IMAGE_SIZE * 4, 255);
		std::vector<u8> grey = checker;

		for (u32 texel = 0; texel < IMAGE_SIZE * IMAGE_SIZE; ++texel)
		{
			std::fill_n(grey.begin() + static_cast<std::ptrdiff_t>(texel) * 4, 3, MEAN_GREY);
			const bool isDark = ((texel % IMAGE_SIZE + texel / IMAGE_SIZE) & 1u) != 0;

			if (isDark)
			{
				std::fill_n(checker.begin() + static_cast<std::ptrdiff_t>(texel) * 4, 3, u8{ 0 });
			}
		}

		const render::ViewerCamera view;
		std::vector<u8> checkerImage;
		std::vector<u8> greyImage;
		Check(context, render::ViewerSetModel(viewer, model), "model uploaded");
		Check(context, render::ViewerSetGraphTexture(viewer, 0, grey.data(), IMAGE_SIZE, IMAGE_SIZE), "grey image bound");
		Check(context, render::ViewerRender(viewer, view, &greyImage), "renders the grey image");
		Check(context, render::ViewerSetGraphTexture(viewer, 0, checker.data(), IMAGE_SIZE, IMAGE_SIZE), "checker bound");
		Check(context, render::ViewerRender(viewer, view, &checkerImage), "renders the checker");

		const render::gputest::PictureDifference difference = render::gputest::ComparePictures(greyImage, checkerImage, 8);
		std::printf("    checker against grey: mean %.3f, bad pixels %.5f\n", difference.m_Mean, difference.m_BadFraction);

		Check
		(
			context,
			checkerImage.size() == greyImage.size() && difference.m_BadFraction < 0.01,
			"a fine checker looks like its mean grey"
		);
	}

	// An image of a graph material repeats on every device, plain or sRGB: texture coordinates moved by whole numbers show
	// the same picture.
	void RunViewerGraphImageRepeats(TestContext& context)
	{
		std::printf("image of a graph material outside 0..1\n");
		Fixture fixture;
		BuildImageTexture(fixture);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		const bool isLowered = fixture.m_IsValid &&
			material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics);

		Check(context, isLowered, "lowered");
		material::Optimize(ir);
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		constexpr u32 SIZE = 128;
		render::ModelViewer viewer;

		if (!render::CreateModelViewer(viewer, *context.m_Device, SIZE, SIZE, shaderDirectory))
		{
			Check(context, false, "viewer created (pbr shaders compiled?)");

			return;
		}

		constexpr u64 MATERIAL_KEY = 4243;
		constexpr f32 WHOLE_TILES = 2.0f;
		const render::ModelAsset original = render::MakeMaterialGridModel(1, 1);
		render::ModelAsset moved = original;

		for (render::ModelPrimitive& primitive : moved.m_Primitives)
		{
			for (render::Vertex& vertex : primitive.m_Mesh.m_Vertices)
			{
				vertex.m_Uv[0] += WHOLE_TILES;
				vertex.m_Uv[1] += WHOLE_TILES;
			}
		}

		Check(context, render::ViewerSetEnvironment(viewer, BuildViewerEnvironment()), "environment uploaded");
		render::ViewerSetGraphMaterial
		(
			viewer,
			*context.m_ShaderService,
			MATERIAL_KEY,
			material::EmitHLSL(ir, { .m_HasSwatchEntry = false }),
			ir.m_Parameters,
			material::PlaceParameters(ir),
			render::AlphaMode::OPAQUE_SURFACE
		);

		const render::MaterialProgramState state = render::ViewerWaitGraphMaterial(viewer);
		Check(context, state == render::MaterialProgramState::READY, "graph material compiled");
		render::ViewerUseGraphMaterial(viewer, true);

		for (const bool isSrgb : { false, true })
		{
			const u8* const texels = context.m_TexturePixels.data();
			const render::ViewerCamera view;
			std::vector<u8> originalImage;
			std::vector<u8> movedImage;
			Check(context, render::ViewerSetGraphTexture(viewer, 0, texels, 4, 4, isSrgb), "image bound");
			Check(context, render::ViewerSetModel(viewer, original), "model uploaded");
			Check(context, render::ViewerRender(viewer, view, &originalImage), "renders inside 0..1");
			Check(context, render::ViewerSetModel(viewer, moved), "moved model uploaded");
			Check(context, render::ViewerRender(viewer, view, &movedImage), "renders outside 0..1");

			const render::gputest::PictureDifference difference =
				render::gputest::ComparePictures(originalImage, movedImage, 8);

			std::printf("    mean difference %.3f, bad pixels %.5f\n", difference.m_Mean, difference.m_BadFraction);

			Check
			(
				context,
				movedImage.size() == originalImage.size() && difference.m_Mean < 0.5 && difference.m_BadFraction < 0.001,
				isSrgb ? "an sRGB image repeats" : "a plain image repeats"
			);
		}

		CheckGraphImageIsFiltered(context, viewer, original);
		render::DestroyModelViewer(viewer);
	}

	// geometry_opacity says how much of the surface is there: both previews blend a material whose opacity can be below 1 over
	// what is behind it, and all light of the surface fades with it. The test compares the orange metal at OPACITY with the
	// same material drawn opaque; editing the value to 0 leaves only what is behind, without a recompile. --out saves the
	// pictures.
	void RunOpacity(TestContext& context)
	{
		std::printf("geometry_opacity in both previews\n");
		constexpr f32 OPACITY = 0.3f;
		constexpr u32 SIZE = 256;
		constexpr u32 OPACITY_INPUT = 6;
		constexpr int BLEND_TOLERANCE = 2; // of 255: rounding of the two pictures
		Fixture fixture;
		const graph::NodeHandle surface = BuildOrangeMetalSurface(fixture);
		fixture.SetInputDefault(surface, OPACITY_INPUT, OPACITY);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;

		if (!fixture.m_IsValid ||
			!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
		{
			Check(context, false, "lowered");

			return;
		}

		material::Optimize(ir);
		Check(context, !material::IsSurfaceOpaque(ir), "an opacity below 1 is not opaque");
		const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
		const std::string hlsl = material::EmitHLSL(ir);
		std::vector<f32> parameters;
		u32 opacitySlot = 0;

		for (const material::Vec4& value : ir.m_Parameters)
		{
			if (value.x == OPACITY && value.y == 0.0f)
			{
				opacitySlot = static_cast<u32>(parameters.size() / 4);
			}

			parameters.insert(parameters.end(), { value.x, value.y, value.z, value.w });
		}

		const auto save = [&](const char* name, const std::vector<u8>& rgba)
		{
			if (!context.m_OutputDirectory.empty())
			{
				render::gputest::SavePNG
				(
					context.m_OutputDirectory + "/opacity_" + name + "_" + render::GetBackendName(*context.m_Device) + ".png",
					rgba,
					SIZE,
					SIZE
				);
			}
		};

		// ---- the lit viewport
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::MaterialPreview preview;

		if (!render::CreateMaterialPreview(preview, *context.m_Device, context.m_Blobs, SIZE, renderContext))
		{
			Check(context, false, "preview created");

			return;
		}

		// one program for the opaque picture and one for the blended ones
		constexpr u32 OPAQUE_PROGRAM = 0;
		constexpr u32 BLENDED_PROGRAM = 1;
		constexpr u64 FIRST_PREVIEW_KEY = 901;
		render::MaterialProgram programs[2];
		render::MaterialFeed feeds[2];
		const auto draw = [&](u32 which, render::AlphaMode alphaMode, const std::vector<f32>& values)
		{
			std::vector<u8> rgba;

			render::SyncMaterial
			(
				programs[which],
				feeds[which],
				*context.m_Device,
				*context.m_ShaderService,
				FIRST_PREVIEW_KEY + which,
				1,
				hlsl,
				values,
				places,
				alphaMode
			);

			Check
			(
				context,
				render::WaitMaterial(programs[which]) == render::MaterialProgramState::READY,
				"preview material compiled"
			);

			render::SetPreviewProgram(preview, &programs[which]);
			Check(context, render::RenderPreview(preview, rgba), "the preview renders");
			rgba.resize(static_cast<size_t>(SIZE) * SIZE * 4);

			return rgba;
		};

		const std::vector<u8> opaque = draw(OPAQUE_PROGRAM, render::AlphaMode::OPAQUE_SURFACE, parameters);

		const std::vector<u8> blended = draw(BLENDED_PROGRAM, render::AlphaMode::BLEND, parameters);
		std::vector<f32> edited = parameters;
		edited[static_cast<size_t>(opacitySlot) * 4] = 0.0f;
		const u32 compiledBefore = material::Stats(*context.m_ShaderService).m_Compiled;
		const std::vector<u8> absent = draw(BLENDED_PROGRAM, render::AlphaMode::BLEND, edited);
		Check(context, material::Stats(*context.m_ShaderService).m_Compiled == compiledBefore, "a value edit: no compile");
		save("viewport_opaque", opaque);
		save("viewport_30", blended);

		constexpr size_t CENTER = (static_cast<size_t>(SIZE) * SIZE / 2 + SIZE / 2) * 4;
		constexpr size_t CORNER = 0; // background

		for (size_t channel = 0; channel < 3; ++channel)
		{
			const int background = opaque[CORNER + channel];
			const f32 expected =
				OPACITY * static_cast<f32>(opaque[CENTER + channel]) +
				(1.0f - OPACITY) * static_cast<f32>(background);

			Check
			(
				context,
				std::abs(static_cast<int>(blended[CENTER + channel]) - static_cast<int>(std::lround(expected))) <=
					BLEND_TOLERANCE,
				"the viewport mixes the surface and the background by the opacity"
			);

			Check(context, absent[CENTER + channel] == background, "opacity 0 shows the background");
		}

		render::DestroyMaterialPreview(preview);
		render::DestroyMaterial(programs[OPAQUE_PROGRAM]);
		render::DestroyMaterial(programs[BLENDED_PROGRAM]);

		// ---- the model viewer
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		render::ModelViewer viewer;

		if (!render::CreateModelViewer(viewer, *context.m_Device, SIZE, SIZE, shaderDirectory))
		{
			Check(context, false, "viewer created (pbr shaders compiled?)");

			return;
		}

		render::ModelAsset sphere = render::MakeMaterialGridModel(1, 1);
		Check(context, render::ViewerSetEnvironment(viewer, BuildViewerEnvironment()), "environment uploaded");

		// what is behind: the model's own material, blended with an alpha of 0
		render::ModelAsset invisible = sphere;
		invisible.m_Materials[0].m_AlphaMode = render::AlphaMode::BLEND;
		invisible.m_Materials[0].m_BaseColor[3] = 0.0f;
		const render::ViewerCamera view;
		std::vector<u8> behind;
		Check(context, render::ViewerSetModel(viewer, invisible), "model uploaded");
		Check(context, render::ViewerRender(viewer, view, &behind), "renders what is behind");
		Check(context, render::ViewerSetModel(viewer, sphere), "model uploaded");

		constexpr u64 VIEWER_KEY = 4244;
		const auto drawGraph = [&](render::AlphaMode alphaMode)
		{
			std::vector<u8> rgba;
			render::ViewerSetGraphMaterial
			(
				viewer,
				*context.m_ShaderService,
				VIEWER_KEY,
				material::EmitHLSL(ir, { .m_HasSwatchEntry = false }),
				ir.m_Parameters,
				places,
				alphaMode
			);

			Check(context, render::ViewerWaitGraphMaterial(viewer) == render::MaterialProgramState::READY, "graph compiled");
			render::ViewerUseGraphMaterial(viewer, true);
			Check(context, render::ViewerRender(viewer, view, &rgba), "renders with the graph material");

			return rgba;
		};

		const std::vector<u8> viewerOpaque = drawGraph(render::AlphaMode::OPAQUE_SURFACE);
		const std::vector<u8> viewerBlended = drawGraph(render::AlphaMode::BLEND);
		render::SetMaterialCompileParameter(viewer.m_GraphCompile, opacitySlot, {});
		std::vector<u8> viewerAbsent;
		Check(context, render::ViewerRender(viewer, view, &viewerAbsent), "renders after the edit");
		save("viewer_opaque", viewerOpaque);
		save("viewer_30", viewerBlended);

		Check(context, viewerBlended != viewerOpaque, "the model viewer shows the surface partly");
		Check(context, viewerBlended != viewerAbsent, "and not nothing of it");

		const render::gputest::PictureDifference difference = render::gputest::ComparePictures(viewerAbsent, behind, 8);

		Check
		(
			context,
			viewerAbsent.size() == behind.size() && difference.m_Mean < 0.5 && difference.m_BadFraction < 0.001,
			"opacity 0 shows what is behind in the model viewer"
		);

		render::DestroyModelViewer(viewer);
	}

	// The largest difference of one colour channel between two pictures of the same size; 255 for pictures that do not match.
	int LargestDifference(const std::vector<u8>& first, const std::vector<u8>& second)
	{
		if (first.empty() || first.size() != second.size())
		{
			return 255;
		}

		int largest = 0;

		for (size_t i = 0; i < first.size(); ++i)
		{
			largest = std::max(largest, std::abs(static_cast<int>(first[i]) - static_cast<int>(second[i])));
		}

		return largest;
	}

	// A torus lies partly behind itself. Blended with an opacity close to 1, or computed and equal to 1, it has to look like
	// the opaque one: the far side of the tube must not be painted over the near side, whatever the order of the triangles.
	void RunOpacityOnTorus(TestContext& context)
	{
		std::printf("a blended surface that lies behind itself\n");
		constexpr u32 SIZE = 256;
		constexpr u32 OPACITY_INPUT = 6;
		constexpr u64 PREVIEW_KEY = 910;
		constexpr u64 VIEWER_KEY = 4250;

		struct Case
		{
			const char* m_Name;
			f32 m_Opacity;
			bool m_IsComputed; // opacity x 1.0 from a Multiply node, which no folding removes
			int m_Tolerance; // of 255: the share of what is behind (1 - opacity) and the rounding
		};

		const Case cases[] =
		{
			{
				.m_Name = "99",
				.m_Opacity = 0.99f,
				.m_IsComputed = false,
				.m_Tolerance = 4,
			},
			{
				.m_Name = "computed_1",
				.m_Opacity = 1.0f,
				.m_IsComputed = true,
				.m_Tolerance = 1,
			},
		};

		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		const render::RenderContext renderContext{ .m_Jobs = &jobSystem };
		render::MaterialPreview preview;
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		render::ModelViewer viewer;
		const bool isPreviewMade =
			render::CreateMaterialPreview(preview, *context.m_Device, context.m_Blobs, SIZE, renderContext);

		const bool isViewerMade =
			isPreviewMade && render::CreateModelViewer(viewer, *context.m_Device, SIZE, SIZE, shaderDirectory);

		if (!isViewerMade)
		{
			Check(context, false, "preview and viewer created");

			return;
		}

		render::SetPreviewShape(preview, render::MeshShape::TORUS);
		render::ModelAsset torus = render::MakeMaterialGridModel(1, 1);
		torus.m_Primitives[0].m_Mesh = render::MakeMesh(render::MeshShape::TORUS, 2);
		torus.m_Primitives[0].m_Tangents.clear();
		torus.m_Primitives[0].m_Lods.clear();
		torus.m_Primitives[0].m_LodIndices.clear();
		Check(context, render::ViewerSetEnvironment(viewer, BuildViewerEnvironment()), "environment uploaded");
		Check(context, render::ViewerSetModel(viewer, torus), "torus uploaded");
		const render::ViewerCamera view;
		u64 caseIndex = 0;

		for (const Case& testCase : cases)
		{
			Fixture fixture;
			const graph::NodeHandle surface = BuildOrangeMetalSurface(fixture);

			if (testCase.m_IsComputed)
			{
				const graph::NodeHandle product = fixture.AddNode("Multiply");
				fixture.SetInputDefault(product, 0, testCase.m_Opacity);
				fixture.SetInputDefault(product, 1, 1.0f);
				fixture.AddLink(product, 0, surface, OPACITY_INPUT);
			}
			else
			{
				fixture.SetInputDefault(surface, OPACITY_INPUT, testCase.m_Opacity);
			}

			material::IR ir;
			std::vector<material::Diagnostic> diagnostics;

			if (!fixture.m_IsValid ||
				!material::Lower(fixture.m_Graph, Catalog(), fixture.m_Defaults, { .m_BakeDefaults = false }, ir, diagnostics))
			{
				Check(context, false, "lowered");

				continue;
			}

			material::Optimize(ir);
			Check(context, !material::IsSurfaceOpaque(ir), "the case is drawn blended");
			const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
			std::vector<u8> viewport[2]; // opaque, blended
			std::vector<u8> model[2];

			for (u32 pass = 0; pass < 2; ++pass)
			{
				const render::AlphaMode alphaMode = pass == 0 ? render::AlphaMode::OPAQUE_SURFACE : render::AlphaMode::BLEND;
				render::MaterialProgram program;
				render::SubmitMaterialHLSL
				(
					program,
					*context.m_Device,
					*context.m_ShaderService,
					PREVIEW_KEY + caseIndex,
					material::EmitHLSL(ir),
					ir.m_Parameters,
					places,
					alphaMode,
					false
				);

				Check(context, render::WaitMaterial(program) == render::MaterialProgramState::READY, "preview compiled");
				render::SetPreviewProgram(preview, &program);
				Check(context, render::RenderPreview(preview, viewport[pass]), "the preview renders the torus");
				render::SetPreviewProgram(preview, nullptr);
				render::DestroyMaterial(program);
				render::ViewerSetGraphMaterial
				(
					viewer,
					*context.m_ShaderService,
					VIEWER_KEY + caseIndex,
					material::EmitHLSL(ir, { .m_HasSwatchEntry = false }),
					ir.m_Parameters,
					places,
					alphaMode
				);

				Check
				(
					context,
					render::ViewerWaitGraphMaterial(viewer) == render::MaterialProgramState::READY,
					"graph compiled"
				);

				render::ViewerUseGraphMaterial(viewer, true);
				Check(context, render::ViewerRender(viewer, view, &model[pass]), "the viewer renders the torus");
			}

			const int viewportDifference = LargestDifference(viewport[0], viewport[1]);
			const int modelDifference = LargestDifference(model[0], model[1]);
			std::printf
			(
				"    %s: largest difference %d (viewport), %d (model viewer)\n",
				testCase.m_Name,
				viewportDifference,
				modelDifference
			);

			Check(context, viewportDifference <= testCase.m_Tolerance, "the viewport shows the near side in front");
			Check(context, modelDifference <= testCase.m_Tolerance, "the model viewer shows the near side in front");

			if (!context.m_OutputDirectory.empty())
			{
				const std::string stem = context.m_OutputDirectory + "/torus_" + testCase.m_Name + "_";
				const std::string backend = render::GetBackendName(*context.m_Device);
				render::gputest::SavePNG(stem + "viewport_" + backend + ".png", viewport[1], SIZE, SIZE);
				render::gputest::SavePNG(stem + "viewer_" + backend + ".png", model[1], SIZE, SIZE);
			}

			++caseIndex;
		}

		render::DestroyModelViewer(viewer);
		render::DestroyMaterialPreview(preview);
	}

	// A mirrored instance (negative determinant) draws like the same shape mirrored in its vertices: the front faces stay,
	// and the normal map keeps its relief. Checked for an opaque and for a blended material.
	void RunViewerMirrored(TestContext& context)
	{
		std::printf("mirrored instance in the PBR viewer\n");
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		constexpr u32 SIZE = 128;
		render::ModelViewer viewer;

		if (!render::CreateModelViewer(viewer, *context.m_Device, SIZE, SIZE, shaderDirectory))
		{
			Check(context, false, "viewer created (pbr shaders compiled?)");

			return;
		}

		Check(context, render::ViewerSetEnvironment(viewer, BuildViewerEnvironment()), "environment uploaded");

		const render::ViewerCamera view;

		struct MirrorCase
		{
			render::AlphaMode m_AlphaMode;
			bool m_HasVertexTangents;
			const char* m_Description;
		};

		const MirrorCase cases[] =
		{
			{
				.m_AlphaMode = render::AlphaMode::OPAQUE_SURFACE,
				.m_HasVertexTangents = false,
				.m_Description = "a mirrored opaque instance matches the mirrored vertices",
			},
			{
				.m_AlphaMode = render::AlphaMode::BLEND,
				.m_HasVertexTangents = false,
				.m_Description = "a mirrored blended instance matches the mirrored vertices",
			},
			{
				.m_AlphaMode = render::AlphaMode::OPAQUE_SURFACE,
				.m_HasVertexTangents = true,
				.m_Description = "a mirrored instance with vertex tangents matches the mirrored vertices",
			},
		};

		for (const MirrorCase& mirrorCase : cases)
		{
			render::ModelAsset original = render::MakeNormalMapModel();
			original.m_Materials[0].m_AlphaMode = mirrorCase.m_AlphaMode;

			if (mirrorCase.m_HasVertexTangents)
			{
				Check(context, render::GenerateModelTangents(original, nullptr).m_GeneratedCount == 1, "tangents generated");
			}

			// The reference has the mirroring in its vertices, so its transform stays the identity.
			render::ModelAsset reference = original;
			render::MeshGeometry& mesh = reference.m_Primitives[0].m_Mesh;

			for (render::Vertex& vertex : mesh.m_Vertices)
			{
				vertex.m_Position[0] = -vertex.m_Position[0];
				vertex.m_Normal[0] = -vertex.m_Normal[0];
			}

			for (size_t i = 0; i + 2 < mesh.m_Indices.size(); i += 3)
			{
				std::swap(mesh.m_Indices[i + 1], mesh.m_Indices[i + 2]);
			}

			// A mirrored tangent frame: the tangent mirrors like the positions, and the bitangent sign turns around.
			std::vector<f32>& tangents = reference.m_Primitives[0].m_Tangents;

			for (size_t i = 0; i + render::MODEL_TANGENT_FLOATS <= tangents.size(); i += render::MODEL_TANGENT_FLOATS)
			{
				tangents[i] = -tangents[i];
				tangents[i + 3] = -tangents[i + 3];
			}

			mesh.m_BoundingSphere.m_Center.x = -mesh.m_BoundingSphere.m_Center.x;
			std::vector<u8> referenceImage;
			Check
			(
				context,
				render::ViewerSetModel(viewer, reference) && render::ViewerRender(viewer, view, &referenceImage),
				"renders the mirrored vertices"
			);

			const core::Affine mirroredWorld = MirrorInLocalX(original.m_Instances[0].m_WorldFromLocal);

			std::vector<u8> transformImage;
			Check(context, render::ViewerSetModel(viewer, original), "model uploaded");
			render::ViewerSetInstanceTransforms(viewer, { &mirroredWorld, 1 }, {});
			Check(context, render::ViewerRender(viewer, view, &transformImage), "renders the mirrored transform");

			const render::gputest::PictureDifference difference =
				render::gputest::ComparePictures(referenceImage, transformImage, 8);

			std::printf("    mean difference %.3f, bad pixels %.5f\n", difference.m_Mean, difference.m_BadFraction);

			Check
			(
				context,
				transformImage.size() == referenceImage.size() && difference.m_Mean < 0.5 && difference.m_BadFraction < 0.001,
				mirrorCase.m_Description
			);
		}

		render::DestroyModelViewer(viewer);
	}

	// Creates 1 x 1 textures until the device refuses one. Depth textures that are not sampled come without a sampler of
	// their own, so the pool of textures runs out and no limit on samplers is near.
	std::vector<render::TextureHandle> FillTexturePool(render::Device& device)
	{
		std::vector<render::TextureHandle> textures;

		for (u32 i = 0; i < render::MAX_TEXTURES; ++i)
		{
			const render::TextureHandle texture = render::CreateTexture
			(
				device,
				{
					.m_DebugName = "Filler",
					.m_Width = 1,
					.m_Height = 1,
					.m_Format = render::TextureFormat::D32F,
				}
			);

			if (core::IsNullHandle(texture))
			{
				break;
			}

			textures.push_back(texture);
		}

		return textures;
	}

	// A frame without work: what was destroyed before it has given its places back when it returns.
	void RunEmptyFrame(TestContext& context)
	{
		Check
		(
			context,
			render::BeginFrame(*context.m_Device) && render::EndFrame(*context.m_Device, {}, nullptr),
			"empty frame"
		);
	}

	// What the viewer cannot create or upload is reported, and nothing half made is kept. The failures come from full
	// resource pools and from an environment with too few table values.
	void RunViewerFailures(TestContext& context)
	{
		std::printf("failed uploads in the PBR viewer\n");
		render::Device& device = *context.m_Device;
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		constexpr u32 SIZE = 64;
		render::ModelViewer viewer;

		// Room for the colour target and the shadow map, none for the two default textures.
		std::vector<render::TextureHandle> textures = FillTexturePool(device);

		if (textures.size() < 2)
		{
			Check(context, false, "texture pool filled");

			return;
		}

		for (u32 i = 0; i < 2; ++i)
		{
			render::DestroyTexture(device, textures.back());
			textures.pop_back();
		}

		RunEmptyFrame(context);
		Check
		(
			context,
			!render::CreateModelViewer(viewer, device, SIZE, SIZE, shaderDirectory),
			"a viewer without its default textures is not created"
		);

		for (const render::TextureHandle texture : textures)
		{
			render::DestroyTexture(device, texture);
		}

		RunEmptyFrame(context);

		if (!render::CreateModelViewer(viewer, device, SIZE, SIZE, shaderDirectory))
		{
			Check(context, false, "viewer created (pbr shaders compiled?)");

			return;
		}

		// Room for the vertex buffer, none for the index buffer.
		std::vector<render::BufferHandle> buffers;
		const auto fillBufferTable = [&](size_t count)
		{
			while (buffers.size() < count)
			{
				const render::BufferHandle buffer = render::CreateBuffer
				(
					device,
					{
						.m_DebugName = "Filler",
						.m_Size = 16,
						.m_Usage = render::BUFFER_USAGE_VERTEX,
					}
				);

				if (core::IsNullHandle(buffer))
				{
					break;
				}

				buffers.push_back(buffer);
			}
		};

		fillBufferTable(render::MAX_BUFFERS);

		if (!buffers.empty())
		{
			render::DestroyBuffer(device, buffers.back());
			buffers.pop_back();
		}

		RunEmptyFrame(context);
		const render::ModelAsset grid = render::MakeMaterialGridModel(2, 2);
		Check(context, !render::ViewerSetModel(viewer, grid), "a model without its index buffer is refused");

		Check(context, viewer.m_Draws.m_Count == 0, "no draws of the refused model are left");
		RunEmptyFrame(context);
		const render::BufferHandle released = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "Filler",
				.m_Size = 16,
				.m_Usage = render::BUFFER_USAGE_VERTEX,
			}
		);

		Check(context, !core::IsNullHandle(released), "the refused model's vertex buffer is released");

		render::DestroyBuffer(device, released);

		for (const render::BufferHandle buffer : buffers)
		{
			render::DestroyBuffer(device, buffer);
		}

		buffers.clear();

		RunEmptyFrame(context);
		Check(context, render::ViewerSetModel(viewer, grid), "the model is set once there is room");
		// ViewerRender draws nothing without an environment.
		Check(context, render::ViewerSetEnvironment(viewer, BuildViewerEnvironment()), "environment for the kept model");

		const u64 previousDrawCount = viewer.m_Draws.m_Count;
		const render::BufferHandle previousVertices = viewer.m_Vertices;
		const render::BufferHandle previousIndices = viewer.m_Indices;
		const u64 previousRevision = viewer.m_ContentRevision;
		alignas(16) u8 memory[4] = {};
		core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
		Check
		(
			context,
			!render::ViewerSetModel(viewer, grid, nullptr, nullptr, core::ArenaAllocator(arena)),
			"model packing reports allocation failure"
		);

		Check
		(
			context,
			viewer.m_Draws.m_Count == previousDrawCount &&
			viewer.m_Vertices == previousVertices &&
			viewer.m_Indices == previousIndices &&
			viewer.m_ContentRevision == previousRevision,
			"a packing failure keeps the previous model"
		);

		fillBufferTable(render::MAX_BUFFERS);

		if (!buffers.empty())
		{
			render::DestroyBuffer(device, buffers.back());
			buffers.pop_back();
		}

		RunEmptyFrame(context);
		const render::ModelAsset largerGrid = render::MakeMaterialGridModel(3, 3);
		Check(context, !render::ViewerSetModel(viewer, largerGrid), "a failed replacement is refused");
		Check
		(
			context,
			viewer.m_Draws.m_Count == previousDrawCount &&
			viewer.m_Vertices == previousVertices &&
			viewer.m_Indices == previousIndices &&
			viewer.m_ContentRevision == previousRevision,
			"a failed replacement keeps the previous model"
		);

		render::ViewerCamera defaultView;
		std::vector<u8> pixels;
		Check(context, render::ViewerRender(viewer, defaultView, &pixels), "the previous model still renders");

		for (const render::BufferHandle buffer : buffers)
		{
			render::DestroyBuffer(device, buffer);
		}

		buffers.clear();
		RunEmptyFrame(context);
		Check(context, render::ViewerSetModel(viewer, largerGrid), "the 3 x 3 model is set once there is room");

		Check(context, viewer.m_Draws.m_Count != previousDrawCount, "the replacement model has a different draw count");

		const render::BakedIBL ibl = BuildViewerEnvironment();
		render::BakedIBL shortTable = ibl;
		shortTable.m_BrdfLut.resize(shortTable.m_BrdfLut.size() / 2);
		Check(context, !render::ViewerSetEnvironment(viewer, shortTable), "an environment that cannot be uploaded is refused");

		Check
		(
			context,
			core::IsNullHandle(viewer.m_SpecularCube) && core::IsNullHandle(viewer.m_BrdfLut),
			"no texture of the refused environment is left"
		);

		Check(context, render::ViewerSetEnvironment(viewer, ibl), "the whole environment is accepted");

		// Exporters often write one sampler per texture: a file can name more equal samplers than the device holds.
		render::ModelAsset manySamplers = render::MakeMaterialGridModel(2, 2);
		manySamplers.m_Samplers.resize(render::MAX_SAMPLERS);
		Check(context, render::ViewerSetModel(viewer, manySamplers), "a model with many equal samplers is set");

		// Replacing the previous model gives back a slot or two, so one spare sampler would fit even on a full device.
		constexpr u32 SPARE_SAMPLERS = 8;
		render::SamplerHandle spares[SPARE_SAMPLERS];
		u32 createdSpares = 0;

		for (render::SamplerHandle& spare : spares)
		{
			spare = render::CreateSampler(device, { .m_DebugName = "Spare" });
			createdSpares += core::IsNullHandle(spare) ? 0 : 1;
		}

		Check(context, createdSpares == SPARE_SAMPLERS, "equal samplers of a model leave room on the device");

		for (const render::SamplerHandle spare : spares)
		{
			render::DestroySampler(device, spare);
		}

		render::DestroyModelViewer(viewer);
	}

	// The viewer allocates through the allocator it is given: with a tracking allocator, a model's draws, materials, samplers
	// and LOD tables show up in it, and destroying the viewer gives every byte back.
	void RunViewerAllocator(TestContext& context)
	{
		std::printf("model viewer allocations\n");
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		constexpr u32 SIZE = 64;
		core::AllocationTracker tracker
		{
			.m_Parent = core::HeapAllocator(),
			.m_Name = "viewer",
			.m_GuardSize = 16,
		};

		render::ModelViewer viewer;

		const core::Allocator allocator = core::TrackingAllocator(tracker);

		if (!render::CreateModelViewer(viewer, *context.m_Device, SIZE, SIZE, shaderDirectory, allocator))
		{
			Check(context, false, "viewer created (pbr shaders compiled?)");

			return;
		}

		const core::AllocationStats created = core::GetAllocationStats(tracker);
		const render::ModelAsset grid = render::MakeMaterialGridModel(2, 2);
		Check(context, render::ViewerSetModel(viewer, grid), "the model is set");

		const core::AllocationStats withModel = core::GetAllocationStats(tracker);
		const u64 recordBytes = viewer.m_Draws.m_Count * sizeof(render::ViewerDraw) +
			viewer.m_Materials.m_Count * sizeof(render::ViewerMaterial) +
			viewer.m_Samplers.m_Count * sizeof(render::SamplerHandle);

		Check(context, viewer.m_Draws.m_Count > 0 && recordBytes > 0, "the model has draws, materials and samplers");
		Check
		(
			context,
			withModel.m_AllocationCount > created.m_AllocationCount,
			"the model's records come from the viewer's allocator"
		);

		Check(context, withModel.m_LiveBytes >= created.m_LiveBytes + recordBytes, "the records are live in the tracker");
		Check(context, core::CheckGuards(tracker) == 0, "no record overran its guard bytes");

		render::DestroyModelViewer(viewer);
		const core::AllocationStats destroyed = core::GetAllocationStats(tracker);
		Check
		(
			context,
			destroyed.m_LiveBytes == 0 && destroyed.m_LiveCount == 0,
			"destroying the viewer frees every allocation"
		);

		Check(context, destroyed.m_FreeCount == destroyed.m_AllocationCount, "every allocation was freed once");
	}

	// The frame graph on the GPU: a chain of four passes through three transient textures of equal format and size. The
	// pool aliases the first and the third (two GPU textures serve three transients); the last pass clears the imported
	// target to green and the readback must see exactly that. A second frame reuses the same GPU textures (no growth).
	void RunFrameGraph(TestContext& context)
	{
		std::printf("frame graph on the GPU\n");
		render::Device& device = *context.m_Device;
		constexpr u32 SIZE = 64;
		const render::TextureHandle target = render::CreateTexture
		(
			device,
			{
				.m_DebugName = "FgTarget",
				.m_Width = SIZE,
				.m_Height = SIZE,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);

		render::FrameGraph graph;
		render::FrameGraphPool pool;
		render::FrameGraphGPUPool gpuPool;
		const render::FrameGraphTextureDesc desc =
		{
			.m_DebugName = "T",
			.m_Width = SIZE,
			.m_Height = SIZE,
			.m_Format = render::TextureFormat::RGBA8,
		};

		std::vector<render::TextureHandle> firstFrameTextures;

		for (int frame = 0; frame < 2; ++frame)
		{
			render::ResetFrameGraph(graph);
			const render::FrameGraphTexture outputTexture = render::ImportTexture
			(
				graph,
				{
					.m_DebugName = "Target",
					.m_Width = SIZE,
					.m_Height = SIZE,
					.m_Format = render::TextureFormat::RGBA8,
				},
				false,
				render::PackTextureHandle(target)
			);

			render::MarkOutput(graph, outputTexture);
			render::FrameGraphTexture a;
			render::FrameGraphTexture b;
			render::FrameGraphTexture c;
			u32 executedPassCount = 0;
			render::AddPass
			(
				graph,
				"P1",
				[&](render::FrameGraphPassBuilder& builder)
				{
					a = render::CreateTransientTexture(builder, desc);
					render::WriteColorAttachment
					(
						builder,
						a,
						{
							.m_HasClear = true,
							.m_ClearValue =
							{
								{ 1.0f, 0.0f, 0.0f, 1.0f },
							},
						}
					);
				},
				[&](const render::FrameGraphPassContext&)
				{
					++executedPassCount;
				}
			);

			render::AddPass
			(
				graph,
				"P2",
				[&](render::FrameGraphPassBuilder& builder)
				{
					render::SampleTexture(builder, a);
					b = render::CreateTransientTexture(builder, desc);
					render::WriteColorAttachment
					(
						builder,
						b,
						{
							.m_HasClear = true,
							.m_ClearValue =
							{
								{ 0.0f, 0.0f, 1.0f, 1.0f },
							},
						}
					);
				},
				[&](const render::FrameGraphPassContext&)
				{
					++executedPassCount;
				}
			);

			render::AddPass
			(
				graph,
				"P3",
				[&](render::FrameGraphPassBuilder& builder)
				{
					render::SampleTexture(builder, b);
					c = render::CreateTransientTexture(builder, desc);
					render::WriteColorAttachment
					(
						builder,
						c,
						{
							.m_HasClear = true,
							.m_ClearValue =
							{
								{ 1.0f, 1.0f, 0.0f, 1.0f },
							},
						}
					);
				},
				[&](const render::FrameGraphPassContext&)
				{
					++executedPassCount;
				}
			);

			render::AddPass
			(
				graph,
				"P4",
				[&](render::FrameGraphPassBuilder& builder)
				{
					render::SampleTexture(builder, c);
					render::WriteColorAttachment
					(
						builder,
						outputTexture,
						{
							.m_HasClear = true,
							.m_ClearValue =
							{
								{ 0.0f, 1.0f, 0.0f, 1.0f },
							},
						}
					);
				},
				[&](const render::FrameGraphPassContext&)
				{
					++executedPassCount;
				}
			);

			render::AddPass
			(
				graph,
				"Readback",
				[&](render::FrameGraphPassBuilder& builder)
				{
					render::ReadbackTexture(builder, outputTexture);
				},
				[](const render::FrameGraphPassContext&)
				{
				}
			);

			const bool compiled = render::CompileFrameGraph(graph, pool);
			Check(context, compiled, "graph compiles");
			const bool frameBegan = render::BeginFrame(device);
			Check(context, frameBegan, "BeginFrame");

			if (!compiled || !frameBegan)
			{
				if (frameBegan)
				{
					render::EndFrame(device, {}, nullptr);
				}

				render::DestroyGPUPool(gpuPool, device);
				render::DestroyTexture(device, target);

				return;
			}

			const render::FrameGraphExecuteResult result =
				render::ExecuteFrameGraph(graph, pool, gpuPool, device, render::RenderContext{});

			std::vector<u8> pixels;
			const bool submitted = render::FinishFrameGraph(device, result, &pixels);
			Check(context, result.m_Ok && submitted && executedPassCount == 4, "four render passes recorded and submitted");

			Check
			(
				context,
				graph.m_Stats.m_RenderPassCount == 4 &&
				graph.m_Stats.m_UsedPoolSlotCount == 2 &&
				graph.m_Stats.m_TransientTextureCount == 3,
				"four render passes, three transients in two pool slots"
			);

			// Each pass clears its target and nobody draws; only the last store (the output) matters. It is green,
			// and every pixel is checked.
			bool green = pixels.size() == SIZE * SIZE * 4;

			for (size_t p = 0; green && p + 3 < pixels.size(); p += 4)
			{
				green = pixels[p] == 0 && pixels[p + 1] == 255 && pixels[p + 2] == 0 && pixels[p + 3] == 255;
			}

			Check(context, green, "the readback of the target is the colour the last pass cleared");

			if (frame == 0)
			{
				firstFrameTextures = gpuPool.m_Textures;
			}
			else
			{
				Check(context, gpuPool.m_Textures == firstFrameTextures, "the second frame reuses the same GPU textures");
			}
		}

		render::DestroyGPUPool(gpuPool, device);
		render::DestroyTexture(device, target);
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0); // a crash must not swallow the progress lines
	render::gputest::CommonOptions options;
	TestContext context;

	for (int i = 1; i < argc; ++i)
	{
		if (render::gputest::ParseCommonOption(argc, argv, i, options))
		{
			continue;
		}

		if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc)
		{
			context.m_OutputDirectory = argv[++i];
		}
	}

	if (material::FindDXC().empty())
	{
		// Where the build has to make the shader blobs, a missing DXC is a failure; elsewhere a visible skip.
		std::printf("%s: DXC not found\n", ARE_SHADER_BLOBS_REQUIRED ? "FAIL" : "SKIP");

		return ARE_SHADER_BLOBS_REQUIRED ? 1 : EXIT_SKIPPED;
	}

	render::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	char shaderDir[512];
	render::DefaultShaderDirectory(shaderDir, sizeof shaderDir);

	const bool hasBlobs = render::LoadShaderBlobs(shaderDir, render::UsesSPIRVShaders(device), context.m_Blobs);

	if (!hasBlobs)
	{
		std::printf("%s: fixed shaders not compiled\n", ARE_SHADER_BLOBS_REQUIRED ? "FAIL" : "SKIP");
		render::DestroyDevice(device);

		return ARE_SHADER_BLOBS_REQUIRED ? 1 : EXIT_SKIPPED;
	}

	if (!device.m_Capabilities.m_SupportsRgba32FColor)
	{
		std::printf("SKIP: no RGBA32F colour target\n");
		render::DestroyDevice(device);

		return EXIT_SKIPPED;
	}

	context.m_Device = &device;
	// A private work and cache folder per run: the service's default folder is shared by every process, and two test runs
	// compiling the same text at the same time would overwrite each other's temporary files.
	const std::filesystem::path privateDirectory =
		std::filesystem::temp_directory_path() / ("prismlab_material_test_" + std::to_string(SDL_GetTicksNS()));

	jobs::JobSystem compileJobs(TEST_WORKER_COUNT);
	context.m_ShaderService = material::ShaderServiceCreate
	(
		{
			.m_CacheDirectory = privateDirectory.string(),
			.m_DxilFolder = material::FindDxilFolder(),
		},
		&compileJobs
	);

	if (context.m_ShaderService == nullptr)
	{
		std::printf("FAIL: the shader service cannot be created\n");
		render::DestroyDevice(device);

		return 1;
	}

	std::printf
	(
		"material golden on %s, DXC %s\n",
		render::GetBackendName(device),
		material::DXCPath(*context.m_ShaderService).c_str()
	);

	// A 4 x 4 image with distinct texels, bound to slot 0 of every program (the interpreter gets the same pixels).
	context.m_TexturePixels.resize(4 * 4 * 4);

	for (u32 i = 0; i < 16; ++i)
	{
		context.m_TexturePixels[i * 4 + 0] = static_cast<u8>((i * 37 + 20) % 256);
		context.m_TexturePixels[i * 4 + 1] = static_cast<u8>((i * 91 + 60) % 256);
		context.m_TexturePixels[i * 4 + 2] = static_cast<u8>((i * 53 + 140) % 256);
		context.m_TexturePixels[i * 4 + 3] = 255;
	}

	context.m_Texture = render::CreateTexture
	(
		device,
		{
			.m_DebugName = "FixtureImage",
			.m_Width = 4,
			.m_Height = 4,
			.m_Format = render::TextureFormat::RGBA8,
		}
	);

	if (render::BeginFrame(device))
	{
		const bool isUploaded = render::UploadToTexture(device, context.m_Texture, context.m_TexturePixels.data(), 4, 4);
		Check(context, isUploaded, "the fixture texture upload is accepted");
		render::EndFrame(device, {}, nullptr);
	}

	context.m_CpuTextures[0] =
	{
		.m_Rgba8 = context.m_TexturePixels.data(),
		.m_Width = 4,
		.m_Height = 4,
	};

	void (*const fixtures[])(Fixture&) =
	{
		BuildOrangeMetal,
		BuildCheckerFresnel,
		BuildFullGraph,
		BuildImageTexture,
		BuildMathNegative,
		BuildMathZero,
	};

	for (void (*build)(Fixture&) : fixtures)
	{
		RunFixture(context, build, false);
		RunFixture(context, build, true);
	}

	const u32 randomCount = engine::test::EnvironmentNumber("PRISMLAB_RANDOM_GPU_SEEDS", DEFAULT_RANDOM_GRAPH_COUNT);

	if (randomCount > 0)
	{
		RunRandomMaterials(context, engine::test::EnvironmentNumber("PRISMLAB_RANDOM_GPU_FIRST_SEED", 1), randomCount);
	}

	RunTextureSlot(context);
	RunEditorFeed(context);
	RunBrightEmission(context);
	RunEditorPreview(context);
	RunViewerGraph(context);
	RunViewerGraphImageRepeats(context);
	RunOpacity(context);
	RunOpacityOnTorus(context);
	RunViewerMirrored(context);
	RunViewerFailures(context);
	RunViewerAllocator(context);
	RunFrameGraph(context);
	render::DestroyTexture(device, context.m_Texture);
	material::ShaderServiceDestroy(context.m_ShaderService);
	std::error_code ignored;
	std::filesystem::remove_all(privateDirectory, ignored);
	render::DestroyDevice(device);

	return render::gputest::FinishTest(context.m_FailureCount);
}
