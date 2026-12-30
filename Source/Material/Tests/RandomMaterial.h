// Source/Material/Tests/RandomMaterial.h
// Random material graphs for the tests that compare two ways of evaluating one material (MaterialRandomGraphTests.cpp on the
// CPU, Source/Render/Tests/MaterialGPUTest.cpp against the GPU). The same seed gives the same graph everywhere.

#pragma once

#include <iterator>

#include "Material/MaterialX.h"
#include "Material/NodeCatalog.h"
#include "Test/RandomSource.h"

namespace material::test
{
	inline constexpr u32 MAXIMUM_NODE_COUNT = 24;

	inline bool CanLink(SocketType from, SocketType to)
	{
		const bool isColorOrVector = to == SocketType::COLOR || to == SocketType::VEC3;
		const bool isBroadcast = from == SocketType::FLOAT && (isColorOrVector || to == SocketType::VEC2);
		const bool isColorAsVector = isColorOrVector && (from == SocketType::COLOR || from == SocketType::VEC3);

		return from == to || isBroadcast || isColorAsVector;
	}

	// Whole numbers, zeros and numbers near an edge as often as any others.
	inline f32 RandomNumber(engine::test::RandomSource& random)
	{
		constexpr f32 EDGES[] = { 0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 1e-6f, 1e6f, -0.25f, 0.333333343f, 3.0f };

		return random.Below(2) == 0 ? EDGES[random.Below(static_cast<u32>(std::size(EDGES)))] : random.Unit() * 8.0f - 4.0f;
	}

	// Links some inputs of node `to` to earlier nodes and types a value into some of the others.
	inline void FillInputs
	(
		const NodeCatalog& catalogue,
		MaterialDescription& description,
		engine::test::RandomSource& random,
		u32 to
	)
	{
		const u32 toType = description.m_Nodes[to].m_Type;

		for (u32 input = 0; input < catalogue.m_InputCount[toType]; ++input)
		{
			const u32 toRow = catalogue.m_InputBegin[toType] + input;
			const u32 action = random.Below(4);

			for (u32 attempt = 0; action < 2 && to > 0 && attempt < 6; ++attempt)
			{
				const u32 from = random.Below(to);
				const u32 fromType = description.m_Nodes[from].m_Type;
				const u32 outputCount = catalogue.m_OutputCount[fromType];

				if (outputCount == 0)
				{
					continue;
				}

				const u32 output = random.Below(outputCount);
				const u32 fromRow = catalogue.m_OutputBegin[fromType] + output;

				if (CanLink(catalogue.m_Sockets.m_Type[fromRow], catalogue.m_Sockets.m_Type[toRow]))
				{
					description.m_Links.push_back
					(
						{
							.m_FromNode = from,
							.m_FromOutput = output,
							.m_ToNode = to,
							.m_ToInput = input,
						}
					);

					break;
				}
			}

			const bool isLinked = !description.m_Links.empty() &&
				description.m_Links.back().m_ToNode == to &&
				description.m_Links.back().m_ToInput == input;

			if (!isLinked && action != 3 && catalogue.m_Sockets.m_DefaultType[toRow] == DefaultType::VALUE)
			{
				const Vec4 value =
				{
					.x = RandomNumber(random),
					.y = RandomNumber(random),
					.z = RandomNumber(random),
				};

				description.m_Values.push_back
				(
					{
						.m_Node = to,
						.m_Input = input,
						.m_Value = value,
					}
				);
			}
		}
	}

	// Nodes of random types in topological order, then one surface and one output.
	inline MaterialDescription MakeRandomDescription(const NodeCatalog& catalogue, engine::test::RandomSource& random)
	{
		const u32 surfaceType = FindNodeType(catalogue, "OpenPbrSurface");
		const u32 outputType = FindNodeType(catalogue, "MaterialOutput");
		MaterialDescription description;
		const u32 nodeCount = 1 + random.Below(MAXIMUM_NODE_COUNT);

		while (description.m_Nodes.size() < nodeCount)
		{
			const u32 type = random.Below(catalogue.Count());

			if (type != surfaceType && type != outputType)
			{
				description.m_Nodes.push_back({ .m_Type = type });
			}
		}

		description.m_Nodes.push_back({ .m_Type = surfaceType });
		description.m_Nodes.push_back({ .m_Type = outputType });

		for (u32 node = 0; node <= nodeCount; ++node)
		{
			FillInputs(catalogue, description, random, node);
		}

		description.m_Links.push_back({ .m_FromNode = nodeCount, .m_ToNode = nodeCount + 1 });

		return description;
	}
} // namespace material::test
