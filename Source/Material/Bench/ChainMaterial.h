// Source/Material/Bench/ChainMaterial.h
// Shared by the material benchmarks: a wall-clock helper and a generated material of N nodes.

#pragma once

#include <chrono>

#include "Material/NodeCatalog.h"

namespace material::bench
{
	inline double NowSeconds()
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	// A chain: uv -> texture -> (Multiply colour, MixColor, ...) repeated, plus float math on a side chain, into a surface.
	inline void BuildChain(graph::Graph& g, const NodeCatalog& catalog, u32 nodeCount)
	{
		auto add = [&](const char* typeName)
		{
			graph::NodeHandle n;
			AddMaterialNode(g, catalog, FindNodeType(catalog, typeName), &n);

			return n;
		};

		auto linkSockets = [&](graph::NodeHandle a, u32 out, graph::NodeHandle b, u32 in)
		{
			graph::AddLink
			(
				g,
				graph::FindSocket(g, a, graph::Direction::OUTPUT, out),
				graph::FindSocket(g, b, graph::Direction::INPUT, in),
				nullptr
			);
		};

		const graph::NodeHandle uv = add("TextureCoordinate");
		graph::NodeHandle color = add("ImageTexture");
		linkSockets(uv, 0, color, 0);
		graph::NodeHandle scalar = add("Value");

		for (u32 i = 0; i + 6 < nodeCount; i += 2)
		{
			const graph::NodeHandle mix = add(i % 4 == 0 ? "MixColor" : "MultiplyColor");
			linkSockets(color, 0, mix, i % 4 == 0 ? 1 : 0);
			color = mix;
			static constexpr const char* const MATH_NODE_NAMES[] = { "Add", "Multiply", "Power" };
			const graph::NodeHandle math = add(MATH_NODE_NAMES[i % 3]);
			linkSockets(scalar, 0, math, 0);
			scalar = math;
		}

		const graph::NodeHandle clamp = add("Clamp");
		linkSockets(scalar, 0, clamp, 0);
		const graph::NodeHandle surface = add("OpenPbrSurface");
		linkSockets(color, 0, surface, 0);
		linkSockets(clamp, 0, surface, 2);
		const graph::NodeHandle output = add("MaterialOutput");
		linkSockets(surface, 0, output, 0);
	}
} // namespace material::bench
