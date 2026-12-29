// Source/Material/InterpretPacket.h
// A packet evaluator for the material IR: PACKET_WIDTH pixels at once, one SIMD lane per pixel.
//
// How it works:
//   - It walks the IR once (instruction-major).
//   - Every value is four component vectors (x, y, z, w) of core::simd::Float4.
//   - Operations that map to exactly rounded SIMD arithmetic run vectorised.
//   - The others call the scalar EvaluateOp / SampleTexture per lane.
//     They are divide, power, min / max, trigonometry, floor, smooth step, remap, normalise, the builtin calls and
//     texture sampling.
//   - So every lane equals what Interpret gives that pixel (bit for bit where core::simd::IS_BITWISE_EXACT; see Core/SIMD.h).
//
// USAGE: ReservePacketScratch(scratch, ir) once, then InterpretPacket(...) per packet; read results with PacketValueAt.
//
// MEMORY:
//   - All storage lives in the PacketScratch; InterpretPacket and PacketValueAt never allocate once it is reserved.
//   - A scratch belongs to one caller at a time (InterpretImage gives each logical slot its own).

#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Material/Compiler.h"

namespace material
{
	// Pixels per packet = lanes of core::simd::Float4.
	inline constexpr u32 PACKET_WIDTH = 4;

	// Per-caller storage of the packet evaluator and of the scalar tail (the 1 .. PACKET_WIDTH - 1 pixels at a row end).
	struct PacketScratch
	{
		// value v, component c, lane l at ((v * 4 + c) * PACKET_WIDTH + l); 64 bytes per IR value
		std::vector<f32> m_Lanes;
		// the values of one scalar Interpret call
		std::vector<Vec4> m_ScalarValues;
	};

	// Sizes the scratch for `ir` (zero-filled). Call again when the IR changes; reuse it between packets and images.
	void ReservePacketScratch(PacketScratch& scratch, const IR& ir);

	// Evaluates every instruction of `ir` for PACKET_WIDTH pixels: inputs[lane] is what Interpret would get for that pixel.
	// `parameters` overrides ir.m_Parameters when not empty, like Interpret. The scratch must be reserved for `ir`.
	void InterpretPacket
	(
		const IR& ir,
		const MaterialInputs* inputs,
		const std::vector<Vec4>& parameters,
		PacketScratch& scratch
	);

	// The value of instruction `valueId` for one lane after InterpretPacket.
	Vec4 PacketValueAt(const PacketScratch& scratch, u32 valueId, u32 lane);
} // namespace material
