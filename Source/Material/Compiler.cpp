// Source/Material/Compiler.cpp
// Lowering (graph -> IR), IR validation, optimisation (constant folding + CSE in one forward pass, then DCE with
// compaction) and the CPU reference interpreter. EvaluateOp is the single definition of every op's arithmetic:
// folding uses it, the interpreter uses it, and HLSLBackend.cpp mirrors it line by line (tests compare both).

#include "Material/Compiler.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "Core/Array.h"
#include "Core/Assert.h"
#include "Core/Hash.h"
#include "Jobs/JobSystem.h"

namespace
{

	constexpr f32 CHECKER_DARK = 0.2f;
	constexpr f32 CHECKER_LIGHT = 0.8f;
	// Inputs of an op-texture kind (NodeCatalog.cpp checks the shape): uv, scale (multiplies uv), slot (compile-time).
	constexpr u32 TEXTURE_UV_INPUT = 0;
	constexpr u32 TEXTURE_SCALE_INPUT = 1;
	constexpr u32 TEXTURE_SLOT_INPUT = 2;
	constexpr f32 TEXEL_CENTER = 0.5f;
	constexpr f32 BYTE_MAX = 255.0f;
	// The largest texel coordinate SampleTexture converts to an integer.
	// A float beyond the range of i64 (or NaN) makes the conversion undefined;
	// 2^40 texels is far past any texture, and a float has no fractional bits that large anyway.
	constexpr f32 MAX_TEXEL_COORDINATE = 1099511627776.0f;
	// The longest common-subexpression key: op and type (1 byte each), a constant's value, then one u32 per argument of the
	// op with the most arguments (SURFACE).
	constexpr u32 CSE_KEY_MAX_BYTES =
		static_cast<u32>(2 + sizeof(material::Vec4) + material::SURFACE_FIELD_COUNT * sizeof(u32));
	// Slots of the CSE table per instruction (a power of two at least twice the count keeps probe runs short).
	constexpr u32 CSE_TABLE_SLOTS_PER_INSTRUCTION = 2;
	constexpr u32 CSE_TABLE_MINIMUM_SLOTS = 16;

	// The common-subexpression key of one instruction, as bytes: two constants match only when their bits do.
	struct CSEKey
	{
		u8 m_Bytes[CSE_KEY_MAX_BYTES] = {};
		u32 m_Length = 0;
	};

	// The common-subexpression table of one Optimize run, on its scratch allocator: two columns by slot.
	struct CSETable
	{
		core::Array<u32> m_Instructions; // instruction id, material::INVALID_VALUE = empty slot
		core::Array<u64> m_Hashes; // core::HashBytes64 of the key of m_Instructions
	};

	void AddDiagnostic
	(
		std::vector<material::Diagnostic>& diagnostics,
		material::DiagnosticCode code,
		graph::NodeHandle node,
		u32 slot,
		std::string message
	)
	{
		material::Diagnostic diagnostic;
		diagnostic.m_Code = code;
		diagnostic.m_Node = node;
		diagnostic.m_Slot = slot;
		diagnostic.m_Message = std::move(message);
		diagnostics.push_back(std::move(diagnostic));
	}

	// A warning: the compiler repaired something and the result is still usable, so Lower does not fail on it.
	void AddWarning
	(
		std::vector<material::Diagnostic>& diagnostics,
		material::DiagnosticCode code,
		graph::NodeHandle node,
		u32 slot,
		std::string message
	)
	{
		material::Diagnostic diagnostic;
		diagnostic.m_Code = code;
		diagnostic.m_Severity = material::DiagnosticSeverity::WARNING;
		diagnostic.m_Node = node;
		diagnostic.m_Slot = slot;
		diagnostic.m_Message = std::move(message);
		diagnostics.push_back(std::move(diagnostic));
	}

	f32 Component(const material::Vec4& v, u32 i)
	{
		return i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w;
	}

	void SetComponent(material::Vec4& v, u32 i, f32 value)
	{
		(i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w) = value;
	}

	// Zeroes the components a type does not have, so DOT and NORMALIZE can work on all four.
	material::Vec4 MaskToType(material::Vec4 v, material::ValueType type)
	{
		const u32 n = ComponentCount(type);

		for (u32 i = n; i < 4; ++i)
		{
			SetComponent(v, i, 0.0f);
		}

		return v;
	}

	template <typename F>
	material::Vec4 PerComponent(const material::Vec4& a, F f)
	{
		return { f(a.x), f(a.y), f(a.z), f(a.w) };
	}

	template <typename F>
	material::Vec4 PerComponent(const material::Vec4& a, const material::Vec4& b, F f)
	{
		return { f(a.x, b.x), f(a.y, b.y), f(a.z, b.z), f(a.w, b.w) };
	}

	f32 Dot4(const material::Vec4& a, const material::Vec4& b)
	{
		return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
	}

	f32 Saturate(f32 x)
	{
		return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
	}

	f32 SquareRootOrZero(f32 x)
	{
		return x > 0.0f ? std::sqrt(x) : 0.0f;
	}

	f32 Fraction(f32 x)
	{
		return x - std::floor(x);
	}

	// The edges are compared first, so equal or reversed edges never divide.
	f32 SmoothStep(f32 value, f32 low, f32 high)
	{
		if (value >= high)
		{
			return 1.0f;
		}

		if (value <= low)
		{
			return 0.0f;
		}

		const f32 position = (value - low) / (high - low);

		return position * position * (3.0f - 2.0f * position);
	}

	// Linear, not clamped; an empty source range gives toLow.
	f32 Remap(f32 value, f32 fromLow, f32 fromHigh, f32 toLow, f32 toHigh)
	{
		const f32 range = fromHigh - fromLow;
		const f32 position = range != 0.0f ? (value - fromLow) / range : 0.0f;

		return toLow + position * (toHigh - toLow);
	}

	struct LinkIndex
	{
		// by input socket slot: the output feeding it, or a null handle
		core::Array<graph::SocketHandle> m_From;
	};

	// False when the scratch allocator (the one `index.m_From` uses) is out of memory.
	bool BuildLinkIndex(const graph::Graph& g, LinkIndex& index)
	{
		core::Array<graph::LinkHandle> links(index.m_From.m_Allocator);

		if (!graph::ListLinks(g, links))
		{
			return false;
		}

		for (graph::LinkHandle link : links)
		{
			graph::LinkRecord linkRecord;
			graph::FindLinkRecord(g, link, &linkRecord);

			const bool isGrowNeeded = index.m_From.m_Count <= linkRecord.m_ToSocket.m_Index;
			bool isGrown = true;

			if (isGrowNeeded)
			{
				isGrown = core::SetCount(index.m_From, linkRecord.m_ToSocket.m_Index + 1);
			}

			if (!isGrown)
			{
				return false;
			}

			index.m_From[linkRecord.m_ToSocket.m_Index] = linkRecord.m_FromSocket;
		}

		return true;
	}
} // namespace

namespace
{
	// Everything one Lower call shares: the inputs, the output IR and the per-node scratch arrays.
	struct LowerState
	{
		graph::Graph& m_Graph;
		const material::NodeCatalog& m_Catalog;
		const material::SocketDefaults& m_Defaults;
		const material::LowerOptions& m_Options;
		material::IR& m_Ir;
		std::vector<material::Diagnostic>& m_Diagnostics;
		LinkIndex m_Links;
		core::Array<u32> m_ValueOfOutput; // by output socket slot
		core::Array<material::SocketType> m_TypeOfOutput;
		core::Array<graph::SocketHandle> m_InputSockets;
		core::Array<graph::SocketHandle> m_OutputSockets;
		core::Array<u32> m_Arguments;
		u32 m_OutputNodeCount = 0; // the ones that lowered
		bool m_HasOutputNode = false; // also when an error skipped it
	};

	// The catalogue rows of the node being lowered.
	struct NodeRows
	{
		graph::NodeHandle m_Node;
		u32 m_Type = 0;
		u32 m_InputBegin = 0;
		u32 m_InputCount = 0;
		u32 m_OutputBegin = 0;
		u32 m_OutputCount = 0;
	};

	enum class StepResult : u8
	{
		OK,
		SKIP_NODE, // diagnostics were added; go on with the next node
		OUT_OF_MEMORY,
	};

	// Adds the out-of-scratch-memory diagnostic and returns false.
	bool ReportOutOfMemory(std::vector<material::Diagnostic>& diagnostics)
	{
		AddDiagnostic(diagnostics, material::DiagnosticCode::OUT_OF_MEMORY, {}, 0, "out of scratch memory while lowering");

		return false;
	}

	// The output feeding an input socket, or a null handle.
	graph::SocketHandle LinkedFrom(const LowerState& state, graph::SocketHandle inputSocket)
	{
		return inputSocket.m_Index < state.m_Links.m_From.m_Count
			? state.m_Links.m_From[inputSocket.m_Index]
			: graph::SocketHandle{};
	}

	// The "input 'x' of kind <tail>" message shared by the per-input diagnostics.
	std::string InputMessage(const LowerState& state, const NodeRows& nk, u32 row, const char* tail)
	{
		return std::string("input '") + state.m_Catalog.m_Sockets.m_Name[row] + "' of " + state.m_Catalog.m_Name[nk.m_Type] +
			tail;
	}

	// Finds the sockets of a node and checks that they match its kind: count and types, slot by slot.
	StepResult ResolveSockets(LowerState& state, const NodeRows& nk)
	{
		graph::Graph& g = state.m_Graph;
		const material::NodeCatalog& catalog = state.m_Catalog;
		const graph::NodeHandle node = nk.m_Node;
		const graph::SocketHandle extraInput = graph::FindSocket(g, node, graph::Direction::INPUT, nk.m_InputCount);
		bool isShapeValid = !graph::IsValid(g, extraInput);

		if (isShapeValid)
		{
			const graph::SocketHandle extraOutput = graph::FindSocket(g, node, graph::Direction::OUTPUT, nk.m_OutputCount);
			isShapeValid = !graph::IsValid(g, extraOutput);
		}

		core::Clear(state.m_InputSockets);
		core::Clear(state.m_OutputSockets);

		const bool hasInputSockets = core::SetCount(state.m_InputSockets, nk.m_InputCount);

		if (!hasInputSockets)
		{
			return StepResult::OUT_OF_MEMORY;
		}

		const bool hasOutputSockets = core::SetCount(state.m_OutputSockets, nk.m_OutputCount);

		if (!hasOutputSockets)
		{
			return StepResult::OUT_OF_MEMORY;
		}

		for (u32 slot = 0; slot < nk.m_InputCount && isShapeValid; ++slot)
		{
			state.m_InputSockets[slot] = graph::FindSocket(g, node, graph::Direction::INPUT, slot);

			graph::SocketRecord socketRecord;
			isShapeValid = graph::FindSocketRecord(g, state.m_InputSockets[slot], &socketRecord) == graph::Error::NONE &&
				socketRecord.m_Type == static_cast<graph::SocketTypeID>(catalog.m_Sockets.m_Type[nk.m_InputBegin + slot]);
		}

		for (u32 slot = 0; slot < nk.m_OutputCount && isShapeValid; ++slot)
		{
			state.m_OutputSockets[slot] = graph::FindSocket(g, node, graph::Direction::OUTPUT, slot);

			graph::SocketRecord socketRecord;
			isShapeValid = graph::FindSocketRecord(g, state.m_OutputSockets[slot], &socketRecord) == graph::Error::NONE &&
				socketRecord.m_Type == static_cast<graph::SocketTypeID>(catalog.m_Sockets.m_Type[nk.m_OutputBegin + slot]);
		}

		if (!isShapeValid)
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				material::DiagnosticCode::SOCKET_MISMATCH,
				node,
				0,
				"the sockets of this node do not match its kind " + catalog.m_Name[nk.m_Type]
			);

			return StepResult::SKIP_NODE;
		}

		return StepResult::OK;
	}

	// Reads the compile-time texture slot input into `textureSlot`; false when it is linked or not finite.
	bool ReadTextureSlot(LowerState& state, const NodeRows& nk, u32 slot, u32& textureSlot)
	{
		CORE_ASSERT(slot < state.m_InputSockets.m_Count);
		const material::NodeCatalog& catalog = state.m_Catalog;
		const u32 row = nk.m_InputBegin + slot;
		const graph::SocketHandle socket = state.m_InputSockets[slot];

		// The slot picks a binding, so it is part of the shader text: a typed value, never a parameter or a link.
		if (graph::IsValid(state.m_Graph, LinkedFrom(state, socket)))
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				material::DiagnosticCode::NOT_CONSTANT,
				nk.m_Node,
				slot,
				InputMessage(state, nk, row, " is read when compiling; type a number instead of linking it")
			);

			return false;
		}

		const size_t defaultCount = state.m_Defaults.m_IsSet.size();
		const bool isSet = socket.m_Index < defaultCount && state.m_Defaults.m_IsSet[socket.m_Index];
		const f32 typed = isSet
			? state.m_Defaults.m_Value[socket.m_Index].x
			: catalog.m_Sockets.m_Default[row].x;

		if (!std::isfinite(typed))
		{
			// NaN passes both range tests below, and converting it to an integer is undefined.
			AddDiagnostic
			(
				state.m_Diagnostics,
				material::DiagnosticCode::NON_FINITE_CONSTANT,
				nk.m_Node,
				slot,
				InputMessage(state, nk, row, " is infinite or NaN; type a slot number")
			);

			return false;
		}

		const f32 value = std::round(typed);
		const f32 lastSlot = static_cast<f32>(material::TEXTURE_SLOT_COUNT - 1);

		// The slot is moved to the nearest binding; say so, because the author most likely meant another texture.
		if (value < 0.0f || value > lastSlot)
		{
			AddWarning
			(
				state.m_Diagnostics,
				material::DiagnosticCode::TEXTURE_SLOT_CLAMPED,
				nk.m_Node,
				slot,
				InputMessage(state, nk, row, " names a texture slot that does not exist; the nearest slot is used")
			);
		}

		textureSlot = value <= 0.0f                     ? 0u
			: value >= material::TEXTURE_SLOT_COUNT - 1 ? material::TEXTURE_SLOT_COUNT - 1
			: static_cast<u32>(value);

		return true;
	}

	// Lowers a linked input, splatting a scalar where a vector is wanted; false on a failed source or type mismatch.
	bool LowerLinkedInput(LowerState& state, const NodeRows& nk, u32 slot, graph::SocketHandle from)
	{
		CORE_ASSERT(slot < state.m_Arguments.m_Count);
		const u32 row = nk.m_InputBegin + slot;
		const material::SocketType wantedType = state.m_Catalog.m_Sockets.m_Type[row];
		const material::SourceRef source
		{
			.m_Node = nk.m_Node,
			.m_IsOutput = 0,
			.m_Slot = static_cast<u8>(slot),
		};

		const u32 linkedValue =
			from.m_Index < state.m_ValueOfOutput.m_Count
				? state.m_ValueOfOutput[from.m_Index]
				: material::INVALID_VALUE;

		if (linkedValue == material::INVALID_VALUE)
		{
			return false; // the source node failed; it has its own diagnostic
		}

		const material::ValueType linkedType = material::ValueTypeOf(state.m_TypeOfOutput[from.m_Index]);
		const material::ValueType neededType = material::ValueTypeOf(wantedType);
		const u32 neededComponentCount = ComponentCount(neededType);

		if (linkedType == neededType)
		{
			state.m_Arguments[slot] = linkedValue;
		}
		else if (linkedType == material::ValueType::F1 && neededComponentCount > 1)
		{
			state.m_Arguments[slot] =
				material::AppendInstruction(state.m_Ir, material::Op::SPLAT, neededType, { linkedValue }, 0, source);
		}
		else
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				material::DiagnosticCode::TYPE_MISMATCH,
				nk.m_Node,
				slot,
				InputMessage
				(
					state,
					nk,
					row,
					(std::string(" cannot take a ") +
						material::SocketTypeName(state.m_TypeOfOutput[from.m_Index])).c_str()
				)
			);

			return false;
		}

		return true;
	}

	// Lowers an unlinked input: a parameter, a baked constant or an attribute; false when it must be linked.
	bool LowerUnlinkedInput(LowerState& state, const NodeRows& nk, u32 slot)
	{
		CORE_ASSERT(slot < state.m_Arguments.m_Count);
		const material::NodeCatalog& catalog = state.m_Catalog;
		material::IR& ir = state.m_Ir;
		const u32 row = nk.m_InputBegin + slot;
		const material::SocketType wantedType = catalog.m_Sockets.m_Type[row];
		const material::SourceRef source
		{
			.m_Node = nk.m_Node,
			.m_IsOutput = 0,
			.m_Slot = static_cast<u8>(slot),
		};

		switch (catalog.m_Sockets.m_DefaultType[row])
		{
			case material::DefaultType::LINK_REQUIRED:
				AddDiagnostic
				(
					state.m_Diagnostics,
					material::DiagnosticCode::REQUIRED_INPUT_UNLINKED,
					nk.m_Node,
					slot,
					InputMessage(state, nk, row, " must be connected")
				);

				return false;
			case material::DefaultType::ATTRIBUTE:
				state.m_Arguments[slot] = material::AppendInstruction
				(
					ir,
					material::Op::ATTRIBUTE,
					material::ValueTypeOf(wantedType),
					{},
					static_cast<u32>(catalog.m_Sockets.m_Attribute[row]),
					source
				);

				break;
			case material::DefaultType::VALUE:
			{
				const graph::SocketHandle socket = state.m_InputSockets[slot];
				const size_t defaultCount = state.m_Defaults.m_IsSet.size();
				const bool isSet = socket.m_Index < defaultCount && state.m_Defaults.m_IsSet[socket.m_Index];
				const material::Vec4 value = MaskToType
				(
					isSet
						? state.m_Defaults.m_Value[socket.m_Index]
						: catalog.m_Sockets.m_Default[row],
					material::ValueTypeOf(wantedType)
				);

				if (state.m_Options.m_BakeDefaults)
				{
					ir.m_Constants.push_back(value);
					state.m_Arguments[slot] = material::AppendInstruction
					(
						ir,
						material::Op::CONSTANT,
						material::ValueTypeOf(wantedType),
						{},
						static_cast<u32>(ir.m_Constants.size() - 1),
						source
					);
				}
				else
				{
					ir.m_Parameters.push_back(value);
					ir.m_ParameterSource.push_back(source);
					state.m_Arguments[slot] = material::AppendInstruction
					(
						ir,
						material::Op::PARAMETER,
						material::ValueTypeOf(wantedType),
						{},
						static_cast<u32>(ir.m_Parameters.size() - 1),
						source
					);
				}

				break;
			}
		}

		return true;
	}

	// Inputs: linked values (converted), or defaults as parameters / constants / attributes.
	StepResult LowerInputs(LowerState& state, const NodeRows& nk, u32& textureSlot)
	{
		core::Clear(state.m_Arguments);

		if (!core::SetCount(state.m_Arguments, nk.m_InputCount, material::INVALID_VALUE))
		{
			return StepResult::OUT_OF_MEMORY;
		}

		CORE_ASSERT(state.m_InputSockets.m_Count == nk.m_InputCount);
		bool areInputsValid = true;

		for (u32 slot = 0; slot < nk.m_InputCount; ++slot)
		{
			const graph::SocketHandle from = LinkedFrom(state, state.m_InputSockets[slot]);

			if (state.m_Catalog.m_NodeOp[nk.m_Type] == material::Op::TEXTURE &&
				slot == TEXTURE_SLOT_INPUT)
			{
				areInputsValid = ReadTextureSlot(state, nk, slot, textureSlot) && areInputsValid;
			}
			else if (graph::IsValid(state.m_Graph, from))
			{
				areInputsValid = LowerLinkedInput(state, nk, slot, from) && areInputsValid;
			}
			else
			{
				areInputsValid = LowerUnlinkedInput(state, nk, slot) && areInputsValid;
			}
		}

		return areInputsValid ? StepResult::OK : StepResult::SKIP_NODE;
	}

	// The first one-per-material MaterialOutput node becomes the OUTPUT instruction; later ones are an error.
	void LowerOutputNode(LowerState& state, graph::NodeHandle node)
	{
		if (state.m_OutputNodeCount++ == 0)
		{
			// the first output node's value is read below
			CORE_ASSERT(state.m_Arguments.m_Count > 0);

			material::AppendInstruction
			(
				state.m_Ir,
				material::Op::OUTPUT,
				material::ValueType::NONE,
				{ state.m_Arguments[0] },
				0,
				{
					.m_Node = node,
					.m_IsOutput = 0,
					.m_Slot = 0,
				}
			);
		}
		else
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				material::DiagnosticCode::MULTIPLE_OUTPUTS,
				node,
				0,
				"more than one MaterialOutput node"
			);
		}
	}

	// Prefer the first linked input with a matching value type, then the first unlinked input of the
	// same type. Nodes with no compatible input (generators, surface shaders) evaluate normally.
	u32 FindBypassValue(const LowerState& state, const NodeRows& nk, material::ValueType type)
	{
		u32 linkedValue = material::INVALID_VALUE;
		u32 fallbackInput = material::INVALID_VALUE;

		for (u32 inputSlot = 0; inputSlot < nk.m_InputCount; ++inputSlot)
		{
			if (state.m_Arguments[inputSlot] == material::INVALID_VALUE)
			{
				continue;
			}

			if (material::ValueTypeOf(state.m_Catalog.m_Sockets.m_Type[nk.m_InputBegin + inputSlot]) != type)
			{
				continue;
			}

			if (state.m_Catalog.m_Sockets.m_Name[nk.m_InputBegin + inputSlot] == material::BLEND_FACTOR_INPUT)
			{
				continue;
			}

			const graph::SocketHandle from = LinkedFrom(state, state.m_InputSockets[inputSlot]);

			if (graph::IsValid(state.m_Graph, from))
			{
				linkedValue = state.m_Arguments[inputSlot];
				break;
			}

			if (fallbackInput == material::INVALID_VALUE)
			{
				fallbackInput = state.m_Arguments[inputSlot];
			}
		}

		if (linkedValue == material::INVALID_VALUE)
		{
			linkedValue = fallbackInput;
		}

		return linkedValue;
	}

	// Emits the instruction(s) computing one output socket of a node and returns its value.
	u32 EmitOutputValue(LowerState& state, const NodeRows& nk, u32 slot, u32 textureSlot)
	{
		const material::NodeCatalog& catalog = state.m_Catalog;
		material::IR& ir = state.m_Ir;
		const u32 row = nk.m_OutputBegin + slot;
		const material::Op op = catalog.m_Sockets.m_Op[row];
		const material::ValueType type = material::ValueTypeOf(catalog.m_Sockets.m_Type[row]);
		const material::SourceRef source
		{
			.m_Node = nk.m_Node,
			.m_IsOutput = 1,
			.m_Slot = static_cast<u8>(slot),
		};

		if (op == material::Op::PASS_THROUGH)
		{
			return state.m_Arguments[0];
		}

		if (op == material::Op::TEXTURE)
		{
			const u32 scale = material::AppendInstruction
			(
				ir,
				material::Op::SPLAT,
				material::ValueType::F2,
				{ state.m_Arguments[TEXTURE_SCALE_INPUT] },
				0,
				source
			);

			const u32 uv = material::AppendInstruction
			(
				ir,
				material::Op::MULTIPLY,
				material::ValueType::F2,
				{ state.m_Arguments[TEXTURE_UV_INPUT], scale },
				0,
				source
			);

			return material::AppendInstruction(ir, material::Op::TEXTURE, type, { uv }, textureSlot, source);
		}

		if (op == material::Op::ATTRIBUTE)
		{
			return material::AppendInstruction
			(
				ir,
				material::Op::ATTRIBUTE,
				type,
				{},
				catalog.m_Sockets.m_Immediate[row],
				source
			);
		}

		if (op == material::Op::EXTRACT)
		{
			return material::AppendInstruction
			(
				ir,
				material::Op::EXTRACT,
				type,
				{ state.m_Arguments[0] },
				catalog.m_Sockets.m_Immediate[row],
				source
			);
		}

		return EmitArgs(ir, op, type, state.m_Arguments.m_Items, nk.m_InputCount, catalog.m_Sockets.m_Immediate[row], source);
	}

	// Lowers every output socket of a node and records its value and type; false when scratch memory runs out.
	bool LowerOutputs(LowerState& state, const NodeRows& nk, u32 textureSlot)
	{
		CORE_ASSERT(state.m_OutputSockets.m_Count == nk.m_OutputCount);
		const size_t bypassCount = state.m_Options.m_IsBypassed.size();
		const bool isNodeBypassed = nk.m_Node.m_Index < bypassCount && state.m_Options.m_IsBypassed[nk.m_Node.m_Index] != 0;
		const size_t firstOutputCount = state.m_Options.m_FirstOutputValues.size();

		for (u32 slot = 0; slot < nk.m_OutputCount; ++slot)
		{
			const u32 row = nk.m_OutputBegin + slot;
			const material::SocketType outputType = state.m_Catalog.m_Sockets.m_Type[row];
			u32 linkedValue = material::INVALID_VALUE;

			if (isNodeBypassed)
			{
				linkedValue = FindBypassValue(state, nk, material::ValueTypeOf(outputType));
			}

			// bypassed with a compatible input: pass it straight through
			if (linkedValue == material::INVALID_VALUE)
			{
				linkedValue = EmitOutputValue(state, nk, slot, textureSlot);
			}

			const u32 outputIndex = state.m_OutputSockets[slot].m_Index;

			const bool isGrowNeeded = state.m_ValueOfOutput.m_Count <= outputIndex;
			bool areOutputsGrown = true;

			if (isGrowNeeded)
			{
				areOutputsGrown = core::SetCount(state.m_ValueOfOutput, outputIndex + 1, material::INVALID_VALUE);
			}

			if (isGrowNeeded && areOutputsGrown)
			{
				areOutputsGrown = core::SetCount(state.m_TypeOfOutput, outputIndex + 1, material::SocketType::FLOAT);
			}

			if (!areOutputsGrown)
			{
				return false;
			}

			state.m_ValueOfOutput[outputIndex] = linkedValue;

			if (slot == 0 && nk.m_Node.m_Index < firstOutputCount)
			{
				state.m_Options.m_FirstOutputValues[nk.m_Node.m_Index] = linkedValue;
			}

			state.m_TypeOfOutput[outputIndex] = outputType;
		}

		return true;
	}

	// The instructions from `firstInstruction` on belong to no node: those of an input whose node could not be lowered are not
	// that node's result.
	void ForgetSourceNodes(material::IR& ir, u32 firstInstruction)
	{
		for (u32 i = firstInstruction; i < ir.Count(); ++i)
		{
			ir.m_Source[i].m_Node = {};
		}
	}

	// Lowers one node; false when scratch memory runs out (the diagnostic is added by the caller).
	bool LowerNode(LowerState& state, graph::NodeHandle node)
	{
		graph::NodeRecord nodeRecord;
		graph::FindNodeRecord(state.m_Graph, node, &nodeRecord);
		const material::NodeCatalog& catalog = state.m_Catalog;

		if (nodeRecord.m_Type >= catalog.Count())
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				material::DiagnosticCode::UNKNOWN_TYPE,
				node,
				0,
				"node kind " + std::to_string(nodeRecord.m_Type) + " is not in the catalogue"
			);

			return true;
		}

		const u32 nodeType = nodeRecord.m_Type;
		const NodeRows nk
		{
			.m_Node = node,
			.m_Type = nodeType,
			.m_InputBegin = catalog.m_InputBegin[nodeType],
			.m_InputCount = catalog.m_InputCount[nodeType],
			.m_OutputBegin = catalog.m_OutputBegin[nodeType],
			.m_OutputCount = catalog.m_OutputCount[nodeType],
		};

		const bool isOutputNode = catalog.m_NodeOp[nodeType] == material::Op::OUTPUT;
		state.m_HasOutputNode = state.m_HasOutputNode || isOutputNode;
		const u32 firstInstruction = state.m_Ir.Count();
		StepResult step = ResolveSockets(state, nk);

		if (step == StepResult::OK)
		{
			u32 textureSlot = 0;
			step = LowerInputs(state, nk, textureSlot);

			if (step == StepResult::OK && isOutputNode)
			{
				LowerOutputNode(state, node);
			}
			else if (step == StepResult::OK)
			{
				return LowerOutputs(state, nk, textureSlot);
			}
		}

		if (step == StepResult::SKIP_NODE)
		{
			ForgetSourceNodes(state.m_Ir, firstInstruction);
		}

		return step != StepResult::OUT_OF_MEMORY;
	}
} // namespace

namespace
{
	// ExpectedArgumentCount: the operation takes whatever its type rules say
	constexpr u32 NO_ARGUMENT_COUNT = 0xffffffffu;

	// The number of arguments an operation takes, from the operation and (for a call) its builtin.
	u32 ExpectedArgumentCount(material::Op op, u32 immediate)
	{
		switch (op)
		{
			case material::Op::CONSTANT:
			case material::Op::PARAMETER:
			case material::Op::ATTRIBUTE: return 0;
			case material::Op::SPLAT:
			case material::Op::SATURATE:
			case material::Op::ABSOLUTE:
			case material::Op::SQUARE_ROOT:
			case material::Op::SINE:
			case material::Op::COSINE:
			case material::Op::FLOOR:
			case material::Op::FRACTION:
			case material::Op::LENGTH:
			case material::Op::NORMALIZE:
			case material::Op::EXTRACT:
			case material::Op::OUTPUT:
			case material::Op::TEXTURE: return 1;
			case material::Op::ADD:
			case material::Op::SUBTRACT:
			case material::Op::MULTIPLY:
			case material::Op::DIVIDE:
			case material::Op::POWER:
			case material::Op::MINIMUM:
			case material::Op::MAXIMUM:
			case material::Op::DOT: return 2;
			case material::Op::SMOOTH_STEP:
			case material::Op::MIX:
			case material::Op::COMBINE_XYZ: return 3;
			case material::Op::REMAP: return material::REMAP_ARGUMENT_COUNT;
			case material::Op::SURFACE: return material::SURFACE_FIELD_COUNT;
			case material::Op::CALL:
				// FRESNEL_SCHLICK: ior, normal, view
				return immediate == static_cast<u32>(material::Builtin::CHECKER) ? 2 : 3;
			default: return NO_ARGUMENT_COUNT;
		}
	}

	// Whether every argument of instruction `i` has the value type `type`.
	bool AllArgumentsHaveType(const material::IR& ir, u32 i, material::ValueType type)
	{
		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			if (ir.m_Type[Argument(ir, i, a)] != type)
			{
				return false;
			}
		}

		return true;
	}

	// The value type each SURFACE argument must have, in SurfaceField order (the OpenPbrSurface socket order).
	constexpr material::ValueType SURFACE_FIELD_TYPES[material::SURFACE_FIELD_COUNT] =
	{
		material::ValueType::F3, // BASE_COLOR
		material::ValueType::F1, // BASE_METALNESS
		material::ValueType::F1, // SPECULAR_ROUGHNESS
		material::ValueType::F1, // SPECULAR_IOR
		material::ValueType::F3, // EMISSION_COLOR
		material::ValueType::F3, // GEOMETRY_NORMAL
		material::ValueType::F1, // GEOMETRY_OPACITY
	};

	// Whether a CALL's arguments and result have the types of its builtin.
	// `i` has a valid builtin immediate and argument count.
	bool HasBuiltinSignature(const material::IR& ir, u32 i)
	{
		const material::ValueType type = ir.m_Type[i];
		const material::ValueType first = ir.m_Type[Argument(ir, i, 0)];
		const material::ValueType second = ir.m_Type[Argument(ir, i, 1)];

		if (ir.m_Immediate[i] == static_cast<u32>(material::Builtin::CHECKER))
		{
			return type == material::ValueType::F3 &&
				first == material::ValueType::F2 &&
				second == material::ValueType::F1;
		}

		// FRESNEL_SCHLICK: ior, normal, view
		const material::ValueType third = ir.m_Type[Argument(ir, i, 2)];
		const bool isFresnelSignature = type == material::ValueType::F1 &&
			first == material::ValueType::F1 &&
			second == material::ValueType::F3 &&
			third == material::ValueType::F3;

		return isFresnelSignature;
	}
} // namespace

namespace material
{
	const char* DiagnosticCodeName(material::DiagnosticCode code)
	{
		static const char* const NAMES[] =
		{
			"UNKNOWN_TYPE",
			"SOCKET_MISMATCH",
			"NO_OUTPUT",
			"MULTIPLE_OUTPUTS",
			"REQUIRED_INPUT_UNLINKED",
			"TYPE_MISMATCH",
			"CYCLE",
			"INVALID_IR",
			"NOT_CONSTANT",
			"OUT_OF_MEMORY",
			"NON_FINITE_CONSTANT",
			"TEXTURE_SLOT_CLAMPED",
			"TOO_MANY_INSTRUCTIONS",
		};

		static_assert
		(
			sizeof(NAMES) / sizeof(NAMES[0]) == static_cast<size_t>(material::DiagnosticCode::TOO_MANY_INSTRUCTIONS) + 1
		);

		const u32 index = static_cast<u32>(code);

		return index < sizeof(NAMES) / sizeof(NAMES[0]) ? NAMES[index] : "UNKNOWN_DIAGNOSTIC";
	}

	// The errors among the diagnostics: Lower and the finite check fail on these only.
	u32 CountErrorDiagnostics(const std::vector<material::Diagnostic>& diagnostics)
	{
		u32 errorCount = 0;

		for (const material::Diagnostic& diagnostic : diagnostics)
		{
			errorCount += diagnostic.m_Severity == material::DiagnosticSeverity::ERROR ? 1u : 0u;
		}

		return errorCount;
	}

	void SetDefault(material::SocketDefaults& defaults, graph::SocketHandle socket, material::Vec4 value)
	{
		if (defaults.m_Value.size() <= socket.m_Index)
		{
			defaults.m_Value.resize(socket.m_Index + 1);
			defaults.m_IsSet.resize(socket.m_Index + 1, 0);
		}

		defaults.m_Value[socket.m_Index] = value;
		defaults.m_IsSet[socket.m_Index] = 1;
	}

	static_assert
	(
		static_cast<u64>(material::MAX_SHADER_INSTRUCTIONS) * material::SHADER_COMPILE_STACK_BYTES_PER_INSTRUCTION <=
		jobs::JOB_THREAD_STACK_BYTES / 2
	);

	// False, with a diagnostic on the output node (where the editor shows it), for an IR too large to compile.
	static bool CheckInstructionCount(const material::IR& ir, std::vector<material::Diagnostic>& diagnostics)
	{
		if (ir.Count() <= material::MAX_SHADER_INSTRUCTIONS)
		{
			return true;
		}

		const auto output = std::find(ir.m_Op.begin(), ir.m_Op.end(), material::Op::OUTPUT);
		const graph::NodeHandle outputNode =
			output == ir.m_Op.end() ? graph::NodeHandle{} : ir.m_Source[output - ir.m_Op.begin()].m_Node;
		AddDiagnostic
		(
			diagnostics,
			material::DiagnosticCode::TOO_MANY_INSTRUCTIONS,
			outputNode,
			0,
			"the material needs " + std::to_string(ir.Count()) + " shader instructions, more than the limit of " +
				std::to_string(material::MAX_SHADER_INSTRUCTIONS)
		);

		return false;
	}

	bool Lower
	(
		graph::Graph& g,
		const material::NodeCatalog& catalog,
		const material::SocketDefaults& defaults,
		const material::LowerOptions& options,
		material::IR& ir,
		std::vector<material::Diagnostic>& diagnostics,
		core::Allocator scratch
	)
	{
		material::ClearIR(ir); // keeps the columns' memory for a caller that reuses `ir`
		const u32 errorsBefore = CountErrorDiagnostics(diagnostics);
		std::span<const graph::NodeHandle> order;

		if (graph::TopologicalOrder(g, &order) != graph::Error::NONE)
		{
			AddDiagnostic(diagnostics, material::DiagnosticCode::CYCLE, {}, 0, "the graph has a cycle");

			return false;
		}

		// Temporaries on `scratch`; the per-node arrays are reused for every node (SetCount per node).
		LowerState state
		{
			.m_Graph = g,
			.m_Catalog = catalog,
			.m_Defaults = defaults,
			.m_Options = options,
			.m_Ir = ir,
			.m_Diagnostics = diagnostics,
			.m_Links = { .m_From = core::Array<graph::SocketHandle>(scratch) },
			.m_ValueOfOutput = core::Array<u32>(scratch),
			.m_TypeOfOutput = core::Array<material::SocketType>(scratch),
			.m_InputSockets = core::Array<graph::SocketHandle>(scratch),
			.m_OutputSockets = core::Array<graph::SocketHandle>(scratch),
			.m_Arguments = core::Array<u32>(scratch),
		};

		if (!BuildLinkIndex(g, state.m_Links))
		{
			return ReportOutOfMemory(diagnostics);
		}

		for (graph::NodeHandle node : order)
		{
			if (!LowerNode(state, node))
			{
				return ReportOutOfMemory(diagnostics);
			}
		}

		if (!state.m_HasOutputNode)
		{
			AddDiagnostic(diagnostics, material::DiagnosticCode::NO_OUTPUT, {}, 0, "the material has no MaterialOutput node");
		}

		if (!CheckInstructionCount(ir, diagnostics))
		{
			return false;
		}

		// The message is only built for a broken IR: a valid one (every recompile of a drag) needs no string.
		const bool hasNoErrors = CountErrorDiagnostics(diagnostics) == errorsBefore;
		bool isBroken = false;

		if (hasNoErrors)
		{
			isBroken = !ValidateIR(ir, nullptr);
		}

		if (isBroken)
		{
			std::string error;
			ValidateIR(ir, &error);
			AddDiagnostic(diagnostics, material::DiagnosticCode::INVALID_IR, {}, 0, error);
		}

		return CountErrorDiagnostics(diagnostics) == errorsBefore;
	}

	static bool IsArithmeticOp(material::Op op)
	{
		return op == material::Op::ADD ||
			op == material::Op::SUBTRACT ||
			op == material::Op::MULTIPLY ||
			op == material::Op::DIVIDE ||
			op == material::Op::POWER ||
			op == material::Op::MINIMUM ||
			op == material::Op::MAXIMUM ||
			op == material::Op::ABSOLUTE ||
			op == material::Op::SQUARE_ROOT ||
			op == material::Op::SINE ||
			op == material::Op::COSINE ||
			op == material::Op::FLOOR ||
			op == material::Op::FRACTION ||
			op == material::Op::SMOOTH_STEP ||
			op == material::Op::REMAP;
	}

	// Per-op checks for ops whose immediate indexes a table. Returns nullptr when valid.
	static const char* ValidateIndexOp(const material::IR& ir, u32 i)
	{
		switch (ir.m_Op[i])
		{
			case material::Op::ATTRIBUTE:
				if (ir.m_Immediate[i] >= static_cast<u32>(Attribute::COUNT))
				{
					return "attribute index out of range";
				}

				break;
			case material::Op::EXTRACT:
				if (ir.m_Immediate[i] >= ComponentCount(ir.m_Type[Argument(ir, i, 0)]))
				{
					return "component outside the argument's vector";
				}

				break;
			case material::Op::CONSTANT:
				if (ir.m_Immediate[i] >= ir.m_Constants.size())
				{
					return "constant index out of range";
				}

				break;
			case material::Op::PARAMETER:
				if (ir.m_Immediate[i] >= ir.m_Parameters.size())
				{
					return "parameter slot out of range";
				}

				break;
			default: break;
		}

		return nullptr;
	}

	// Per-op checks for arithmetic ops. Returns nullptr when valid.
	static const char* ValidateArithmeticOp(const material::IR& ir, u32 i)
	{
		const material::ValueType type = ir.m_Type[i];
		const bool hasOne = ir.m_ArgumentCount[i] == 1;
		const bool hasTwo = ir.m_ArgumentCount[i] == 2;

		switch (ir.m_Op[i])
		{
			case material::Op::ADD:
			case material::Op::SUBTRACT:
			case material::Op::MULTIPLY:
			case material::Op::DIVIDE:
			case material::Op::POWER:
			case material::Op::MINIMUM:
			case material::Op::MAXIMUM:
			{
				if (!hasTwo)
				{
					return "needs two arguments of the result type";
				}

				const bool hasMatchingFirst = ir.m_Type[Argument(ir, i, 0)] == type;

				if (!hasMatchingFirst)
				{
					return "needs two arguments of the result type";
				}

				const bool hasMatchingSecond = ir.m_Type[Argument(ir, i, 1)] == type;

				if (!hasMatchingSecond)
				{
					return "needs two arguments of the result type";
				}

				break;
			}
			case material::Op::ABSOLUTE:
			case material::Op::SQUARE_ROOT:
			case material::Op::SINE:
			case material::Op::COSINE:
			case material::Op::FLOOR:
			case material::Op::FRACTION:
			{
				if (!hasOne)
				{
					return "needs one argument of the result type";
				}

				const material::ValueType argumentType = ir.m_Type[Argument(ir, i, 0)];

				if (argumentType != type)
				{
					return "needs one argument of the result type";
				}

				break;
			}
			case material::Op::SMOOTH_STEP:
			case material::Op::REMAP:
				if (!AllArgumentsHaveType(ir, i, type))
				{
					return "needs arguments of the result type";
				}

				break;
			default: break;
		}

		return nullptr;
	}

	static bool IsValidMixOp(const material::IR& ir, u32 i)
	{
		if (ir.m_ArgumentCount[i] != 3)
		{
			return false;
		}

		const material::ValueType type = ir.m_Type[i];
		const bool hasFactor = ir.m_Type[Argument(ir, i, 0)] == material::ValueType::F1;

		if (!hasFactor)
		{
			return false;
		}

		const bool hasMatchingFirst = ir.m_Type[Argument(ir, i, 1)] == type;

		if (!hasMatchingFirst)
		{
			return false;
		}

		const bool hasMatchingSecond = ir.m_Type[Argument(ir, i, 2)] == type;

		return hasMatchingSecond;
	}

	static bool IsValidDotOp(const material::IR& ir, u32 i)
	{
		if (ir.m_ArgumentCount[i] != 2)
		{
			return false;
		}

		if (ir.m_Type[i] != material::ValueType::F1)
		{
			return false;
		}

		const material::ValueType firstType = ir.m_Type[Argument(ir, i, 0)];

		if (firstType == material::ValueType::SURFACE)
		{
			return false;
		}

		const material::ValueType secondType = ir.m_Type[Argument(ir, i, 1)];

		return firstType == secondType;
	}

	// True when every argument of the SURFACE instruction `i` has the type its field requires.
	static bool HasSurfaceFieldTypes(const material::IR& ir, u32 i)
	{
		for (u32 field = 0; field < material::SURFACE_FIELD_COUNT; ++field)
		{
			if (ir.m_Type[Argument(ir, i, field)] != SURFACE_FIELD_TYPES[field])
			{
				return false;
			}
		}

		return true;
	}

	// Type checks of the unary vector ops, COMBINE_XYZ, EXTRACT and CALL. Returns nullptr when valid.
	static const char* ValidateTypedOp(const material::IR& ir, u32 i)
	{
		const material::ValueType type = ir.m_Type[i];

		switch (ir.m_Op[i])
		{
			case material::Op::SATURATE:
			case material::Op::NORMALIZE:
			{
				const bool isUnaryVector = ir.m_ArgumentCount[i] == 1 && type != material::ValueType::SURFACE;

				if (!isUnaryVector)
				{
					return "needs one vector argument of the result type";
				}

				const material::ValueType argumentType = ir.m_Type[Argument(ir, i, 0)];

				if (argumentType != type)
				{
					return "needs one vector argument of the result type";
				}

				break;
			}
			case material::Op::COMBINE_XYZ:
			{
				const bool hasF1Arguments = AllArgumentsHaveType(ir, i, material::ValueType::F1);

				if (type != material::ValueType::F3 || !hasF1Arguments)
				{
					return "needs three f1 arguments and an f3 result";
				}

				break;
			}
			case material::Op::EXTRACT:
				if (type != material::ValueType::F1)
				{
					return "needs an f1 result";
				}

				break;
			case material::Op::CALL:
				if (!HasBuiltinSignature(ir, i))
				{
					return "arguments or result do not match the builtin";
				}

				break;
			default: break;
		}

		return nullptr;
	}

	// True when instruction `i` has exactly one argument and its value type is `type`.
	static bool HasOneArgumentOfType(const material::IR& ir, u32 i, material::ValueType type)
	{
		if (ir.m_ArgumentCount[i] != 1)
		{
			return false;
		}

		const material::ValueType argumentType = ir.m_Type[Argument(ir, i, 0)];

		return argumentType == type;
	}

	// Per-op checks for vector, texture, surface and output ops. Returns nullptr when valid.
	static const char* ValidateVectorOp(const material::IR& ir, u32 i)
	{
		const material::ValueType type = ir.m_Type[i];
		const u32 argumentCount = ir.m_ArgumentCount[i];

		switch (ir.m_Op[i])
		{
			case material::Op::LENGTH:
			{
				if (argumentCount != 1 || type != material::ValueType::F1)
				{
					return "needs one vector argument and an f1 result";
				}

				const material::ValueType argumentType = ir.m_Type[Argument(ir, i, 0)];

				if (argumentType == material::ValueType::SURFACE)
				{
					return "needs one vector argument and an f1 result";
				}

				break;
			}
			case material::Op::MIX:
				if (!IsValidMixOp(ir, i))
				{
					return "needs (f1 factor, a, b) of the result type";
				}

				break;
			case material::Op::DOT:
				if (!IsValidDotOp(ir, i))
				{
					return "needs two equal vector arguments and an f1 result";
				}

				break;
			case material::Op::SPLAT:
				if (!HasOneArgumentOfType(ir, i, material::ValueType::F1))
				{
					return "needs one f1 argument";
				}

				break;
			case material::Op::SURFACE:
				if (argumentCount != material::SURFACE_FIELD_COUNT || type != material::ValueType::SURFACE)
				{
					return "needs the surface fields";
				}

				if (!HasSurfaceFieldTypes(ir, i))
				{
					return "a surface field has the wrong type";
				}

				break;
			case material::Op::TEXTURE:
			{
				const bool hasUv = HasOneArgumentOfType(ir, i, material::ValueType::F2);
				const bool isColorResult = type == material::ValueType::F3 || type == material::ValueType::F4;
				const bool isSlotValid = ir.m_Immediate[i] < material::TEXTURE_SLOT_COUNT;

				if (!hasUv || !isSlotValid || !isColorResult)
				{
					return "needs one f2 uv, a slot below TEXTURE_SLOT_COUNT and an f3 / f4 result";
				}

				break;
			}
			case material::Op::OUTPUT:
				if (!HasOneArgumentOfType(ir, i, material::ValueType::SURFACE))
				{
					return "needs one surface argument";
				}

				break;
			default: break;
		}

		return nullptr;
	}

	// Validates one instruction; returns nullptr when valid, otherwise the failure reason.
	static const char* ValidateInstruction(const material::IR& ir, u32 i)
	{
		const material::Op op = ir.m_Op[i];

		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			if (Argument(ir, i, a) >= i)
			{
				return "argument not defined before use";
			}
		}

		// The immediate of a call selects its arity, so it is checked before the arity.
		if (op == material::Op::CALL && ir.m_Immediate[i] >= static_cast<u32>(material::Builtin::COUNT))
		{
			return "builtin index out of range";
		}

		const bool isArithmetic = IsArithmeticOp(op);

		if (isArithmetic && ir.m_Type[i] == material::ValueType::SURFACE)
		{
			return "arithmetic operations cannot produce a surface";
		}

		const u32 expectedArgumentCount = ExpectedArgumentCount(op, ir.m_Immediate[i]);

		if (expectedArgumentCount != NO_ARGUMENT_COUNT &&
			ir.m_ArgumentCount[i] != expectedArgumentCount)
		{
			return "wrong number of arguments for this operation";
		}

		if (const char* what = ValidateIndexOp(ir, i))
		{
			return what;
		}

		if (const char* what = ValidateArithmeticOp(ir, i))
		{
			return what;
		}

		if (const char* what = ValidateTypedOp(ir, i))
		{
			return what;
		}

		return ValidateVectorOp(ir, i);
	}

	// Writes the reason instruction `i` is invalid into `error` when the caller wants one.
	static void ReportInvalidInstruction(const material::IR& ir, u32 i, const char* what, std::string* error)
	{
		if (error == nullptr)
		{
			return;
		}

		*error = "instruction %" + std::to_string(i) + " (" + OpKeyword(ir.m_Op[i]) + "): " + what;
	}

	bool ValidateIR(const material::IR& ir, std::string* error)
	{
		u32 outputCount = 0;

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			const char* what = ValidateInstruction(ir, i);

			if (what != nullptr)
			{
				ReportInvalidInstruction(ir, i, what, error);

				return false;
			}

			if (ir.m_Op[i] == material::Op::OUTPUT)
			{
				++outputCount;
			}
		}

		if (outputCount != 1)
		{
			if (error)
			{
				*error = "the IR needs exactly one output, has " + std::to_string(outputCount);
			}

			return false;
		}

		return true;
	}

	bool CheckFiniteConstants(const material::IR& ir, std::vector<material::Diagnostic>& diagnostics)
	{
		const auto isFinite = [](const material::Vec4& value)
		{
			const bool isXFinite = std::isfinite(value.x);
			const bool isYFinite = std::isfinite(value.y);
			const bool isZFinite = std::isfinite(value.z);
			const bool isWFinite = std::isfinite(value.w);

			return isXFinite && isYFinite && isZFinite && isWFinite;
		};

		const u32 errorsBefore = CountErrorDiagnostics(diagnostics);

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (ir.m_Op[i] != material::Op::CONSTANT)
			{
				continue;
			}

			const bool isConstantFinite = isFinite(ir.m_Constants[ir.m_Immediate[i]]);

			if (!isConstantFinite)
			{
				// An output slot is reported as slot 0: the diagnostic's slot is an input slot, and the node is what matters.
				AddDiagnostic
				(
					diagnostics,
					material::DiagnosticCode::NON_FINITE_CONSTANT,
					ir.m_Source[i].m_Node,
					ir.m_Source[i].m_IsOutput ? 0 : ir.m_Source[i].m_Slot,
					"the value is infinite or not a number (for example a power or product that overflows)"
				);
			}
		}

		for (u32 p = 0; p < ir.m_Parameters.size(); ++p)
		{
			if (!isFinite(ir.m_Parameters[p]))
			{
				AddDiagnostic
				(
					diagnostics,
					material::DiagnosticCode::NON_FINITE_CONSTANT,
					ir.m_ParameterSource[p].m_Node,
					ir.m_ParameterSource[p].m_Slot,
					"this input holds a value that is infinite or not a number"
				);
			}
		}

		return CountErrorDiagnostics(diagnostics) == errorsBefore;
	}

	// Replaces instruction i by a constant when it is pure arithmetic over constant arguments.
	static void FoldIfConstant(material::IR& ir, u32 i, OptimizeStats& stats)
	{
		const material::Op op = ir.m_Op[i];
		const bool isFoldable = op != material::Op::CONSTANT &&
			op != material::Op::PARAMETER &&
			op != material::Op::ATTRIBUTE &&
			op != material::Op::SURFACE &&
			op != material::Op::OUTPUT &&
			op != material::Op::TEXTURE &&
			ir.m_ArgumentCount[i] > 0;
		bool areArgumentsConstant = isFoldable;

		for (u32 a = 0; a < ir.m_ArgumentCount[i] && areArgumentsConstant; ++a)
		{
			areArgumentsConstant = ir.m_Op[Argument(ir, i, a)] == material::Op::CONSTANT;
		}

		if (!areArgumentsConstant)
		{
			return;
		}

		material::Vec4 args[material::SURFACE_FIELD_COUNT];

		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			args[a] = ir.m_Constants[ir.m_Immediate[Argument(ir, i, a)]];
		}

		ir.m_Constants.push_back(EvaluateOp(op, ir.m_Type[i], ir.m_Immediate[i], args, ir.m_ArgumentCount[i]));

		ir.m_Op[i] = material::Op::CONSTANT;
		ir.m_Immediate[i] = static_cast<u32>(ir.m_Constants.size() - 1);
		ir.m_ArgumentCount[i] = 0;
		++stats.m_Folded;
	}

	static void AppendKeyBytes(CSEKey& key, const void* bytes, size_t byteCount)
	{
		std::memcpy(key.m_Bytes + key.m_Length, bytes, byteCount);
		key.m_Length += static_cast<u32>(byteCount);
	}

	// Builds the common-subexpression key: op, type, immediate (constant value for CONSTANT) and arguments. False when the
	// instruction has more arguments than any valid op (only in an IR that fails ValidateIR): it is then never merged.
	static bool BuildCSEKey(const material::IR& ir, u32 i, CSEKey& key)
	{
		if (ir.m_ArgumentCount[i] > material::SURFACE_FIELD_COUNT)
		{
			return false;
		}

		key.m_Length = 0;
		AppendKeyBytes(key, &ir.m_Op[i], sizeof(material::Op));
		AppendKeyBytes(key, &ir.m_Type[i], sizeof(material::ValueType));

		if (ir.m_Op[i] == material::Op::CONSTANT)
		{
			AppendKeyBytes(key, &ir.m_Constants[ir.m_Immediate[i]], sizeof(material::Vec4));
		}
		else
		{
			AppendKeyBytes(key, &ir.m_Immediate[i], sizeof(u32));
		}

		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			const u32 arg = Argument(ir, i, a);
			AppendKeyBytes(key, &arg, sizeof(u32));
		}

		return true;
	}

	static bool AreKeysEqual(const CSEKey& first, const CSEKey& second)
	{
		if (first.m_Length != second.m_Length)
		{
			return false;
		}

		const int comparison = std::memcmp(first.m_Bytes, second.m_Bytes, first.m_Length);

		return comparison == 0;
	}

	// The first instruction with the key of `instruction`, which is entered when no earlier one has it. The table holds
	// instruction ids by open addressing (power-of-two size); a stored entry's key is rebuilt from the IR, since the forward
	// pass never changes an instruction it has passed.
	static u32 FindOrInsertCSE(const material::IR& ir, CSETable& table, const CSEKey& key, u32 instruction)
	{
		const u64 hash = core::HashBytes64(key.m_Bytes, key.m_Length);
		const u64 mask = table.m_Instructions.m_Count - 1;
		CSEKey storedKey;

		for (u64 slot = hash & mask;; slot = (slot + 1) & mask)
		{
			const u32 stored = table.m_Instructions[slot];

			if (stored == material::INVALID_VALUE)
			{
				table.m_Instructions[slot] = instruction;
				table.m_Hashes[slot] = hash;

				return instruction;
			}

			const bool isSameHash = table.m_Hashes[slot] == hash;

			if (!isSameHash)
			{
				continue;
			}

			const bool hasStoredKey = BuildCSEKey(ir, stored, storedKey);

			if (!hasStoredKey)
			{
				continue;
			}

			const bool isSameKey = AreKeysEqual(key, storedKey);

			if (isSameKey)
			{
				return stored;
			}
		}
	}

	// DCE: live = reachable from OUTPUT.
	static void MarkLiveInstructions(const material::IR& ir, core::Array<u8>& live)
	{
		for (u32 i = ir.Count(); i-- > 0;)
		{
			if (ir.m_Op[i] == material::Op::OUTPUT)
			{
				live[i] = 1;
			}

			if (!live[i])
			{
				continue;
			}

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				live[Argument(ir, i, a)] = 1;
			}
		}
	}

	// The immediate of live instruction `i` in the compacted IR `out`: a constant or parameter moves to its new slot.
	static u32 CompactImmediate(const material::IR& ir, u32 i, core::Array<u32>& newParameterSlot, material::IR& out)
	{
		const u32 immediate = ir.m_Immediate[i];

		if (ir.m_Op[i] == material::Op::CONSTANT)
		{
			out.m_Constants.push_back(ir.m_Constants[immediate]);

			return static_cast<u32>(out.m_Constants.size() - 1);
		}

		if (ir.m_Op[i] != material::Op::PARAMETER)
		{
			return immediate;
		}

		if (newParameterSlot[immediate] == material::INVALID_VALUE)
		{
			newParameterSlot[immediate] = static_cast<u32>(out.m_Parameters.size());
			out.m_Parameters.push_back(ir.m_Parameters[immediate]);
			out.m_ParameterSource.push_back(ir.m_ParameterSource[immediate]);
		}

		return newParameterSlot[immediate];
	}

	// Copies the live instructions of ir into out, compacting values, constants and parameter slots.
	static void CompactLiveInstructions
	(
		const material::IR& ir,
		const core::Array<u8>& live,
		core::Array<u32>& newId,
		core::Array<u32>& newParameterSlot,
		material::IR& out,
		OptimizeStats& stats
	)
	{
		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (!live[i])
			{
				++stats.m_Removed;
				continue;
			}

			const u32 immediate = CompactImmediate(ir, i, newParameterSlot, out);
			u32 args[material::SURFACE_FIELD_COUNT];

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				args[a] = newId[Argument(ir, i, a)];
			}

			newId[i] = EmitArgs(out, ir.m_Op[i], ir.m_Type[i], args, ir.m_ArgumentCount[i], immediate, ir.m_Source[i]);
		}
	}

	// Sizes an empty CSE table for count instructions: a power of two, at least CSE_TABLE_SLOTS_PER_INSTRUCTION slots each.
	// False when the scratch allocator is out of memory.
	static bool ResizeCSETable(CSETable& table, u32 count)
	{
		u64 tableSlotCount = CSE_TABLE_MINIMUM_SLOTS;

		while (tableSlotCount < static_cast<u64>(count) * CSE_TABLE_SLOTS_PER_INSTRUCTION)
		{
			tableSlotCount *= 2;
		}

		const bool hasInstructions = core::SetCount(table.m_Instructions, tableSlotCount, material::INVALID_VALUE);

		if (!hasInstructions)
		{
			return false;
		}

		const bool hasHashes = core::SetCount(table.m_Hashes, tableSlotCount, u64{ 0 });

		return hasHashes;
	}

	OptimizeStats Optimize(material::IR& ir, core::Allocator scratch)
	{
		material::IR spare;

		return Optimize(ir, spare, scratch);
	}

	OptimizeStats Optimize(material::IR& ir, material::IR& spare, core::Allocator scratch)
	{
		const bool isSpareTheInput = &ir == &spare; // compaction clears the spare before it reads the input

		if (isSpareTheInput)
		{
			return Optimize(ir, scratch);
		}

		OptimizeStats stats;
		const u32 count = ir.Count();
		core::Array<u32> remap(scratch);
		core::Array<u8> live(scratch);
		core::Array<u32> newId(scratch);
		core::Array<u32> newParameterSlot(scratch);

		const bool hasRemap = core::SetCount(remap, count);

		if (!hasRemap)
		{
			return stats; // out of scratch memory: the IR is left unoptimised (still valid)
		}

		const bool hasLive = core::SetCount(live, count, u8{ 0 });

		if (!hasLive)
		{
			return stats;
		}

		const bool hasNewId = core::SetCount(newId, count, material::INVALID_VALUE);

		if (!hasNewId)
		{
			return stats;
		}

		const bool hasNewParameterSlot = core::SetCount(newParameterSlot, ir.m_Parameters.size(), material::INVALID_VALUE);

		if (!hasNewParameterSlot)
		{
			return stats;
		}

		CSETable seen{ .m_Instructions = core::Array<u32>(scratch), .m_Hashes = core::Array<u64>(scratch) };
		const bool hasTable = ResizeCSETable(seen, count);

		if (!hasTable)
		{
			return stats;
		}

		CSEKey key;

		for (u32 i = 0; i < count; ++i)
		{
			remap[i] = i;

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				u32& arg = ir.m_Arguments[ir.m_ArgumentBegin[i] + a];
				arg = remap[arg];
			}

			FoldIfConstant(ir, i, stats);

			// CSE: same op, type, immediate and arguments.
			if (ir.m_Op[i] == material::Op::OUTPUT || ir.m_Op[i] == material::Op::PARAMETER)
			{
				continue; // parameters are separate edit slots even with equal values
			}

			if (!BuildCSEKey(ir, i, key))
			{
				continue;
			}

			const u32 first = FindOrInsertCSE(ir, seen, key, i);

			if (first != i)
			{
				remap[i] = first;
				++stats.m_Merged;
			}
		}

		MarkLiveInstructions(ir, live);

		material::ClearIR(spare);
		spare.m_Op.reserve(count);
		CompactLiveInstructions(ir, live, newId, newParameterSlot, spare, stats);

		stats.m_ParametersRemoved = static_cast<u32>(ir.m_Parameters.size() - spare.m_Parameters.size());

		material::SwapIR(ir, spare);

		return stats;
	}

	// Splat, power and the minimum / maximum ops.
	static material::Vec4 EvaluateBinaryMathOp(material::Op op, const material::Vec4* arguments)
	{
		material::Vec4 result;

		switch (op)
		{
			case material::Op::SPLAT:
				result =
				{
					.x = arguments[0].x,
					.y = arguments[0].x,
					.z = arguments[0].x,
					.w = arguments[0].x,
				};

				break;
			case material::Op::POWER:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return x > 0.0f ? std::pow(x, y) : (y == 0.0f ? 1.0f : 0.0f);
					}
				);

				break;
			case material::Op::MINIMUM:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return std::fmin(x, y);
					}
				);

				break;
			case material::Op::MAXIMUM:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return std::fmax(x, y);
					}
				);

				break;
			default: break;
		}

		return result;
	}

	// The basic arithmetic binary per-component ops.
	static material::Vec4 EvaluateBinaryOp(material::Op op, const material::Vec4* arguments)
	{
		material::Vec4 result;

		switch (op)
		{
			case material::Op::ADD:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return x + y;
					}
				);

				break;
			case material::Op::SUBTRACT:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return x - y;
					}
				);

				break;
			case material::Op::MULTIPLY:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return x * y;
					}
				);

				break;
			case material::Op::DIVIDE:
				result = PerComponent
				(
					arguments[0],
					arguments[1],
					[](f32 x, f32 y)
					{
						return y != 0.0f ? x / y : 0.0f;
					}
				);

				break;
			default: break;
		}

		return result;
	}

	// The unary per-component ops.
	static material::Vec4 EvaluateUnaryOp(material::Op op, const material::Vec4* arguments)
	{
		material::Vec4 result;

		switch (op)
		{
			case material::Op::SATURATE:
				result =
				{
					.x = Saturate(arguments[0].x),
					.y = Saturate(arguments[0].y),
					.z = Saturate(arguments[0].z),
					.w = Saturate(arguments[0].w),
				};

				break;
			case material::Op::ABSOLUTE:
				result = PerComponent
				(
					arguments[0],
					[](f32 x)
					{
						return std::fabs(x);
					}
				);

				break;
			case material::Op::SQUARE_ROOT: result = PerComponent(arguments[0], SquareRootOrZero); break;
			case material::Op::SINE:
				result = PerComponent
				(
					arguments[0],
					[](f32 x)
					{
						return std::sin(x);
					}
				);

				break;
			case material::Op::COSINE:
				result = PerComponent
				(
					arguments[0],
					[](f32 x)
					{
						return std::cos(x);
					}
				);

				break;
			case material::Op::FLOOR:
				result = PerComponent
				(
					arguments[0],
					[](f32 x)
					{
						return std::floor(x);
					}
				);

				break;
			case material::Op::FRACTION: result = PerComponent(arguments[0], Fraction); break;
			default: break;
		}

		return result;
	}

	// The interpolation and range-mapping ops.
	static material::Vec4 EvaluateRangeOp(material::Op op, const material::Vec4* arguments)
	{
		material::Vec4 result;

		switch (op)
		{
			case material::Op::SMOOTH_STEP:
				for (u32 i = 0; i < 4; ++i)
				{
					const f32 value = Component(arguments[0], i);
					const f32 low = Component(arguments[1], i);
					const f32 high = Component(arguments[2], i);
					SetComponent(result, i, SmoothStep(value, low, high));
				}

				break;
			case material::Op::REMAP:
				for (u32 i = 0; i < 4; ++i)
				{
					const f32 value = Component(arguments[0], i);
					const f32 fromLow = Component(arguments[1], i);
					const f32 fromHigh = Component(arguments[2], i);
					const f32 toLow = Component(arguments[3], i);
					const f32 toHigh = Component(arguments[4], i);
					SetComponent(result, i, Remap(value, fromLow, fromHigh, toLow, toHigh));
				}

				break;
			case material::Op::MIX:
			{
				const f32 t = arguments[0].x;
				result = PerComponent
				(
					arguments[1],
					arguments[2],
					[t](f32 x, f32 y)
					{
						return x + (y - x) * t;
					}
				);

				break;
			}
			default: break;
		}

		return result;
	}

	// The vector ops that reduce to a scalar or rearrange components.
	static material::Vec4 EvaluateVectorOp(material::Op op, u32 immediate, const material::Vec4* arguments)
	{
		material::Vec4 result;

		switch (op)
		{
			case material::Op::DOT:
				result =
				{
					.x = Dot4(arguments[0], arguments[1]),
					.y = 0.0f,
					.z = 0.0f,
					.w = 0.0f,
				};

				break;
			case material::Op::LENGTH:
				result =
				{
					.x = std::sqrt(Dot4(arguments[0], arguments[0])),
					.y = 0.0f,
					.z = 0.0f,
					.w = 0.0f,
				};

				break;
			case material::Op::NORMALIZE:
			{
				const f32 length = std::sqrt(Dot4(arguments[0], arguments[0]));
				result = length > 0.0f
					? material::Vec4
					{
						.x = arguments[0].x / length,
						.y = arguments[0].y / length,
						.z = arguments[0].z / length,
						.w = arguments[0].w / length,
					}
					: material::Vec4{};
				break;
			}
			case material::Op::COMBINE_XYZ:
				result =
				{
					.x = arguments[0].x,
					.y = arguments[1].x,
					.z = arguments[2].x,
					.w = 0.0f,
				};

				break;
			case material::Op::EXTRACT:
				result =
				{
					.x = Component(arguments[0], immediate),
					.y = 0.0f,
					.z = 0.0f,
					.w = 0.0f,
				};

				break;
			default: break;
		}

		return result;
	}

	// The builtin function call op (checker pattern and Fresnel).
	static material::Vec4 EvaluateCallOp(u32 immediate, const material::Vec4* arguments)
	{
		material::Vec4 result;

		if (immediate == static_cast<u32>(material::Builtin::CHECKER))
		{
			const f32 scale = arguments[1].x;
			const f32 sum = std::floor(arguments[0].x * scale) + std::floor(arguments[0].y * scale);

			const f32 c = (sum - 2.0f * std::floor(sum * 0.5f)) > 0.5f ? CHECKER_LIGHT : CHECKER_DARK;
			result =
			{
				.x = c,
				.y = c,
				.z = c,
				.w = 0.0f,
			};
		}
		else
		{
			const f32 ior = std::isfinite(arguments[0].x) ? std::max(arguments[0].x, 0.0f) : 1.0f;
			const f32 f = (ior - 1.0f) / (ior + 1.0f);
			const f32 f0 = f * f;
			const f32 cosTheta = Saturate(Dot4(arguments[1], arguments[2]));
			const f32 oneMinusCos = 1.0f - cosTheta;
			const f32 oneMinusCos2 = oneMinusCos * oneMinusCos;
			result =
			{
				.x = f0 + (1.0f - f0) * (oneMinusCos2 * oneMinusCos2 * oneMinusCos),
				.y = 0.0f,
				.z = 0.0f,
				.w = 0.0f,
			};
		}

		return result;
	}

	material::Vec4 EvaluateOp
	(
		material::Op op,
		material::ValueType type,
		u32 immediate,
		const material::Vec4* arguments,
		u32 /*argCount: each op knows its arity*/
	)
	{
		material::Vec4 result;

		switch (op)
		{
			case material::Op::ADD:
			case material::Op::SUBTRACT:
			case material::Op::MULTIPLY:
			case material::Op::DIVIDE: result = EvaluateBinaryOp(op, arguments); break;
			case material::Op::SPLAT:
			case material::Op::POWER:
			case material::Op::MINIMUM:
			case material::Op::MAXIMUM: result = EvaluateBinaryMathOp(op, arguments); break;
			case material::Op::SATURATE:
			case material::Op::ABSOLUTE:
			case material::Op::SQUARE_ROOT:
			case material::Op::SINE:
			case material::Op::COSINE:
			case material::Op::FLOOR:
			case material::Op::FRACTION: result = EvaluateUnaryOp(op, arguments); break;
			case material::Op::SMOOTH_STEP:
			case material::Op::REMAP:
			case material::Op::MIX: result = EvaluateRangeOp(op, arguments); break;
			case material::Op::DOT:
			case material::Op::LENGTH:
			case material::Op::NORMALIZE:
			case material::Op::COMBINE_XYZ:
			case material::Op::EXTRACT: result = EvaluateVectorOp(op, immediate, arguments); break;
			case material::Op::CALL: result = EvaluateCallOp(immediate, arguments); break;
			default: break;
		}

		return MaskToType(result, type);
	}

	// A NaN coordinate becomes 0, an infinite or huge one the largest allowed (see MAX_TEXEL_COORDINATE).
	static f32 ClampTexelCoordinate(f32 texel)
	{
		return std::isnan(texel) ? 0.0f : std::clamp(texel, -MAX_TEXEL_COORDINATE, MAX_TEXEL_COORDINATE);
	}

	material::Vec4 SampleTexture(const RGBA8Image& texture, f32 u, f32 v)
	{
		if (!texture.m_Rgba8 || texture.m_Width == 0 || texture.m_Height == 0)
		{
			return
			{
				.x = 1.0f,
				.y = 1.0f,
				.z = 1.0f,
				.w = 1.0f,
			};
		}

		const i64 w = texture.m_Width;
		const i64 h = texture.m_Height;
		// a NaN coordinate samples texel 0; an infinite one the same as the largest allowed
		const f32 tu = ClampTexelCoordinate(u * static_cast<f32>(w) - TEXEL_CENTER);
		const f32 tv = ClampTexelCoordinate(v * static_cast<f32>(h) - TEXEL_CENTER);
		const f32 fu = std::floor(tu);
		const f32 fv = std::floor(tv);
		const f32 au = tu - fu;
		const f32 av = tv - fv;
		auto wrap = [](i64 i, i64 n)
		{
			const i64 m = i % n;

			return m < 0 ? m + n : m;
		};

		const i64 x0 = wrap(static_cast<i64>(fu), w);
		const i64 x1 = wrap(static_cast<i64>(fu) + 1, w);
		const i64 y0 = wrap(static_cast<i64>(fv), h);
		const i64 y1 = wrap(static_cast<i64>(fv) + 1, h);
		auto texel = [&](i64 x, i64 y, u32 c)
		{
			return static_cast<f32>(texture.m_Rgba8[(y * w + x) * 4 + c]) / BYTE_MAX;
		};

		f32 out[4];

		for (u32 c = 0; c < 4; ++c)
		{
			const f32 top = texel(x0, y0, c) + (texel(x1, y0, c) - texel(x0, y0, c)) * au;
			const f32 bottom = texel(x0, y1, c) + (texel(x1, y1, c) - texel(x0, y1, c)) * au;
			out[c] = top + (bottom - top) * av;
		}

		return
		{
			.x = out[0],
			.y = out[1],
			.z = out[2],
			.w = out[3],
		};
	}

	// Computes the value of instruction `i` from the values of its arguments; `args` is scratch for the argument values.
	static void InterpretInstruction
	(
		const material::IR& ir,
		u32 i,
		const MaterialInputs& inputs,
		const std::vector<material::Vec4>& parameterValues,
		std::vector<material::Vec4>& values,
		material::Vec4* args
	)
	{
		const material::Op op = ir.m_Op[i];
		const material::ValueType type = ir.m_Type[i];

		switch (op)
		{
			case material::Op::CONSTANT: values[i] = ir.m_Constants[ir.m_Immediate[i]]; break;
			case material::Op::PARAMETER:
				values[i] = MaskToType
				(
					ir.m_Immediate[i] < parameterValues.size()
						? parameterValues[ir.m_Immediate[i]]
						: material::Vec4{},
					type
				);

				break;
			case material::Op::ATTRIBUTE:
			{
				const Attribute attribute = static_cast<Attribute>(ir.m_Immediate[i]);
				const material::Vec4& v = attribute == Attribute::UV ? inputs.m_Uv
					: attribute == Attribute::NORMAL                 ? inputs.m_Normal
					: attribute == Attribute::POSITION               ? inputs.m_Position
					: inputs.m_ViewDirection;
				values[i] = MaskToType(v, type);
				break;
			}
			case material::Op::TEXTURE:
			{
				const material::Vec4& uv = values[Argument(ir, i, 0)];
				const RGBA8Image white{};
				const RGBA8Image& texture = inputs.m_Textures ? inputs.m_Textures[ir.m_Immediate[i]] : white;
				values[i] = MaskToType(SampleTexture(texture, uv.x, uv.y), type);
				break;
			}
			case material::Op::SURFACE:
			case material::Op::OUTPUT: break; // records, not values
			default:
				for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
				{
					args[a] = values[Argument(ir, i, a)];
				}

				values[i] = EvaluateOp(op, type, ir.m_Immediate[i], args, ir.m_ArgumentCount[i]);
				break;
		}
	}

	// Copies the fields of the surface record feeding OUTPUT instruction `i` into `surface`.
	static void StoreSurface(const material::IR& ir, u32 i, const std::vector<material::Vec4>& values, MaterialSurface& surface)
	{
		const u32 surfaceValue = Argument(ir, i, 0);
		auto field = [&](SurfaceField f)
		{
			return values[Argument(ir, surfaceValue, static_cast<u32>(f))];
		};

		surface.m_BaseColor = field(SurfaceField::BASE_COLOR);
		surface.m_BaseMetalness = field(SurfaceField::BASE_METALNESS).x;
		surface.m_SpecularRoughness = field(SurfaceField::SPECULAR_ROUGHNESS).x;
		surface.m_SpecularIor = field(SurfaceField::SPECULAR_IOR).x;
		surface.m_EmissionColor = field(SurfaceField::EMISSION_COLOR);
		surface.m_GeometryNormal = field(SurfaceField::GEOMETRY_NORMAL);
		surface.m_GeometryOpacity = field(SurfaceField::GEOMETRY_OPACITY).x;
	}

	bool IsSurfaceOpaque(const material::IR& ir)
	{
		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (ir.m_Op[i] != material::Op::OUTPUT)
			{
				continue;
			}

			const u32 surfaceValue = Argument(ir, i, 0);
			const u32 opacity = Argument(ir, surfaceValue, static_cast<u32>(SurfaceField::GEOMETRY_OPACITY));
			const u32 index = ir.m_Immediate[opacity];

			if (ir.m_Op[opacity] == material::Op::CONSTANT)
			{
				return ir.m_Constants[index].x >= FULL_OPACITY;
			}

			return ir.m_Op[opacity] == material::Op::PARAMETER && ir.m_Parameters[index].x >= FULL_OPACITY;
		}

		return true;
	}

	void Interpret
	(
		const material::IR& ir,
		const MaterialInputs& inputs,
		const std::vector<material::Vec4>& params,
		std::vector<material::Vec4>& values,
		MaterialSurface* surface
	)
	{
		const std::vector<material::Vec4>& parameterValues = params.empty() ? ir.m_Parameters : params;
		values.assign(ir.Count(), material::Vec4{});
		material::Vec4 args[material::SURFACE_FIELD_COUNT];

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			InterpretInstruction(ir, i, inputs, parameterValues, values, args);

			if (ir.m_Op[i] == material::Op::OUTPUT && surface)
			{
				StoreSurface(ir, i, values, *surface);
			}
		}
	}
} // namespace material
