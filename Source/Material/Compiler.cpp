// Source/Material/Compiler.cpp
// Lowering (graph -> IR), IR validation, optimisation (constant folding + CSE in one forward pass, then DCE with
// compaction) and the CPU reference interpreter. EvaluateOp is the single definition of every op's arithmetic:
// folding uses it, the interpreter uses it, and HLSLBackend.cpp mirrors it line by line (tests compare both).
#include "Material/Compiler.h"

#include <cmath>
#include <cstring>
#include <string>

#include "Core/Array.h"
#include "Core/Assert.h"
#include "Core/FlatMap.h"

namespace
{
	using material::AppendInstruction;
	using material::Builtin;
	using material::DefaultType;
	using material::Diagnostic;
	using material::DiagnosticCode;
	using material::INVALID_VALUE;
	using material::IR;
	using material::LowerOptions;
	using material::NodeCatalog;
	using material::Op;
	using material::REMAP_ARGUMENT_COUNT;
	using material::SocketDefaults;
	using material::SocketType;
	using material::SocketTypeName;
	using material::SourceRef;
	using material::SURFACE_FIELD_COUNT;
	using material::TEXTURE_SLOT_COUNT;
	using material::ValueType;
	using material::ValueTypeOf;
	using material::Vec4;

	constexpr f32 CHECKER_DARK = 0.2f;
	constexpr f32 CHECKER_LIGHT = 0.8f;
	// Inputs of an op-texture kind (NodeCatalog.cpp checks the shape): uv, scale (multiplies uv), slot (compile-time).
	constexpr u32 TEXTURE_UV_INPUT = 0;
	constexpr u32 TEXTURE_SCALE_INPUT = 1;
	constexpr u32 TEXTURE_SLOT_INPUT = 2;
	constexpr f32 TEXEL_CENTER = 0.5f;
	constexpr f32 BYTE_MAX = 255.0f;

	void AddDiagnostic(
		std::vector<Diagnostic>& diagnostics,
		DiagnosticCode code,
		graph::NodeHandle node,
		u32 slot,
		std::string message
	)
	{
		Diagnostic diagnostic;
		diagnostic.m_Code = code;
		diagnostic.m_Node = node;
		diagnostic.m_Slot = slot;
		diagnostic.m_Message = std::move(message);
		diagnostics.push_back(std::move(diagnostic));
	}

	f32 Component(const Vec4& v, u32 i)
	{
		return i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w;
	}

	void SetComponent(Vec4& v, u32 i, f32 value)
	{
		(i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w) = value;
	}

	// Zeroes the components a type does not have, so DOT and NORMALIZE can work on all four.
	Vec4 MaskToType(Vec4 v, ValueType type)
	{
		const u32 n = ComponentCount(type);

		for (u32 i = n; i < 4; ++i)
		{
			SetComponent(v, i, 0.0f);
		}

		return v;
	}

	template <typename F>
	Vec4 PerComponent(const Vec4& a, F f)
	{
		return { f(a.x), f(a.y), f(a.z), f(a.w) };
	}

	template <typename F>
	Vec4 PerComponent(const Vec4& a, const Vec4& b, F f)
	{
		return { f(a.x, b.x), f(a.y, b.y), f(a.z, b.z), f(a.w, b.w) };
	}

	f32 Dot4(const Vec4& a, const Vec4& b)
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
			graph::GetLink(g, link, &linkRecord);

			if (index.m_From.m_Count <= linkRecord.m_ToSocket.m_Index &&
				!core::SetCount(index.m_From, linkRecord.m_ToSocket.m_Index + 1))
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
		const NodeCatalog& m_Catalog;
		const SocketDefaults& m_Defaults;
		const LowerOptions& m_Options;
		IR& m_Ir;
		std::vector<Diagnostic>& m_Diagnostics;
		LinkIndex m_Links;
		core::Array<u32> m_ValueOfOutput; // by output socket slot
		core::Array<SocketType> m_TypeOfOutput;
		core::Array<graph::SocketHandle> m_InputSockets;
		core::Array<graph::SocketHandle> m_OutputSockets;
		core::Array<u32> m_Arguments;
		u32 m_OutputNodeCount = 0;
	};

	// The catalogue rows of the node being lowered.
	struct NodeKind
	{
		graph::NodeHandle m_Node;
		u32 m_Kind = 0;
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
	bool ReportOutOfMemory(std::vector<Diagnostic>& diagnostics)
	{
		AddDiagnostic
		(
			diagnostics,
			DiagnosticCode::OUT_OF_MEMORY,
			{},
			0,
			"out of scratch memory while lowering"
		);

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
	std::string InputMessage(const LowerState& state, const NodeKind& nk, u32 row, const char* tail)
	{
		return std::string("input '") + state.m_Catalog.m_Sockets.m_Name[row] + "' of " +
			state.m_Catalog.m_Name[nk.m_Kind] + tail;
	}

	// Finds the sockets of a node and checks that they match its kind: count and types, slot by slot.
	StepResult ResolveSockets(LowerState& state, const NodeKind& nk)
	{
		graph::Graph& g = state.m_Graph;
		const NodeCatalog& catalog = state.m_Catalog;
		const graph::NodeHandle node = nk.m_Node;
		bool isShapeValid = !graph::IsValid
							(
								g,
								graph::FindSocket(g, node, graph::Direction::INPUT, nk.m_InputCount)
							) &&
			!graph::IsValid
			(
				g,
				graph::FindSocket(g, node, graph::Direction::OUTPUT, nk.m_OutputCount)
			);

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
			isShapeValid = graph::GetSocket(g, state.m_InputSockets[slot], &socketRecord) ==
					graph::Error::NONE &&
				socketRecord.m_Type ==
					static_cast<graph::SocketTypeID>
					(
						catalog.m_Sockets.m_Type[nk.m_InputBegin + slot]
					);
		}

		for (u32 slot = 0; slot < nk.m_OutputCount && isShapeValid; ++slot)
		{
			state.m_OutputSockets[slot] =
				graph::FindSocket(g, node, graph::Direction::OUTPUT, slot);

			graph::SocketRecord socketRecord;
			isShapeValid = graph::GetSocket(g, state.m_OutputSockets[slot], &socketRecord) ==
					graph::Error::NONE &&
				socketRecord.m_Type ==
					static_cast<graph::SocketTypeID>
					(
						catalog.m_Sockets.m_Type[nk.m_OutputBegin + slot]
					);
		}

		if (!isShapeValid)
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				DiagnosticCode::SOCKET_MISMATCH,
				node,
				0,
				"the sockets of this node do not match its kind " + catalog.m_Name[nk.m_Kind]
			);

			return StepResult::SKIP_NODE;
		}

		return StepResult::OK;
	}

	// Reads the compile-time texture slot input into `textureSlot`; false when it is linked or not finite.
	bool ReadTextureSlot(LowerState& state, const NodeKind& nk, u32 slot, u32& textureSlot)
	{
		CORE_ASSERT(slot < state.m_InputSockets.m_Count);
		const NodeCatalog& catalog = state.m_Catalog;
		const u32 row = nk.m_InputBegin + slot;
		const graph::SocketHandle socket = state.m_InputSockets[slot];

		// The slot picks a binding, so it is part of the shader text: a typed value, never a parameter or a link.
		if (graph::IsValid(state.m_Graph, LinkedFrom(state, socket)))
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				DiagnosticCode::NOT_CONSTANT,
				nk.m_Node,
				slot,
				InputMessage
				(
					state,
					nk,
					row,
					" is read when compiling; type a number instead of linking it"
				)
			);

			return false;
		}

		const bool isSet = socket.m_Index < state.m_Defaults.m_IsSet.size() &&
			state.m_Defaults.m_IsSet[socket.m_Index];
		const f32 typed =
			isSet ? state.m_Defaults.m_Value[socket.m_Index].x
			: catalog.m_Sockets.m_Default[row].x;

		if (!std::isfinite(typed))
		{
			// NaN passes both range tests below, and converting it to an integer is undefined.
			AddDiagnostic
			(
				state.m_Diagnostics,
				DiagnosticCode::NON_FINITE_CONSTANT,
				nk.m_Node,
				slot,
				InputMessage(state, nk, row, " is infinite or NaN; type a slot number")
			);

			return false;
		}

		const f32 value = std::round(typed);
		textureSlot = value <= 0.0f           ? 0u
			: value >= TEXTURE_SLOT_COUNT - 1 ? TEXTURE_SLOT_COUNT - 1
											  : static_cast<u32>(value);

		return true;
	}

	// Lowers a linked input, splatting a scalar where a vector is wanted; false on a failed source or type mismatch.
	bool LowerLinkedInput(LowerState& state, const NodeKind& nk, u32 slot, graph::SocketHandle from)
	{
		CORE_ASSERT(slot < state.m_Arguments.m_Count);
		const u32 row = nk.m_InputBegin + slot;
		const SocketType wantedType = state.m_Catalog.m_Sockets.m_Type[row];
		const SourceRef source{ .m_Node = nk.m_Node,
								.m_IsOutput = 0,
								.m_Slot = static_cast<u8>(slot) };

		const u32 linkedValue = from.m_Index < state.m_ValueOfOutput.m_Count
			? state.m_ValueOfOutput[from.m_Index]
			: INVALID_VALUE;

		if (linkedValue == INVALID_VALUE)
		{
			return false; // the source node failed; it has its own diagnostic
		}

		const ValueType linkedType = ValueTypeOf(state.m_TypeOfOutput[from.m_Index]);
		const ValueType neededType = ValueTypeOf(wantedType);

		if (linkedType == neededType)
		{
			state.m_Arguments[slot] = linkedValue;
		}
		else if (linkedType == ValueType::F1 && ComponentCount(neededType) > 1)
		{
			state.m_Arguments[slot] =
				AppendInstruction(state.m_Ir, Op::SPLAT, neededType, { linkedValue }, 0, source);
		}
		else
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				DiagnosticCode::TYPE_MISMATCH,
				nk.m_Node,
				slot,
				InputMessage
				(
					state,
					nk,
					row,
					(std::string(" cannot take a ") +
					 SocketTypeName(state.m_TypeOfOutput[from.m_Index]))
						.c_str()
				)
			);

			return false;
		}

		return true;
	}

	// Lowers an unlinked input: a parameter, a baked constant or an attribute; false when it must be linked.
	bool LowerUnlinkedInput(LowerState& state, const NodeKind& nk, u32 slot)
	{
		CORE_ASSERT(slot < state.m_Arguments.m_Count);
		const NodeCatalog& catalog = state.m_Catalog;
		IR& ir = state.m_Ir;
		const u32 row = nk.m_InputBegin + slot;
		const SocketType wantedType = catalog.m_Sockets.m_Type[row];
		const SourceRef source{ .m_Node = nk.m_Node,
								.m_IsOutput = 0,
								.m_Slot = static_cast<u8>(slot) };

		switch (catalog.m_Sockets.m_DefaultType[row])
		{
		case DefaultType::LINK_REQUIRED:
			AddDiagnostic
			(
				state.m_Diagnostics,
				DiagnosticCode::REQUIRED_INPUT_UNLINKED,
				nk.m_Node,
				slot,
				InputMessage(state, nk, row, " must be connected")
			);

			return false;
		case DefaultType::ATTRIBUTE:
			state.m_Arguments[slot] = AppendInstruction
			(
				ir,
				Op::ATTRIBUTE,
				ValueTypeOf(wantedType),
				{},
				static_cast<u32>(catalog.m_Sockets.m_Attribute[row]),
				source
			);

			break;
		case DefaultType::VALUE:
		{
			const graph::SocketHandle socket = state.m_InputSockets[slot];
			const bool isSet = socket.m_Index < state.m_Defaults.m_IsSet.size() &&
				state.m_Defaults.m_IsSet[socket.m_Index];
			const Vec4 value = MaskToType
			(
				isSet ? state.m_Defaults.m_Value[socket.m_Index]
					: catalog.m_Sockets.m_Default[row],
				ValueTypeOf(wantedType)
			);

			if (state.m_Options.m_BakeDefaults)
			{
				ir.m_Constants.push_back(value);
				state.m_Arguments[slot] = AppendInstruction
				(
					ir,
					Op::CONSTANT,
					ValueTypeOf(wantedType),
					{},
					static_cast<u32>(ir.m_Constants.size() - 1),
					source
				);
			}
			else
			{
				ir.m_Parameters.push_back(value);
				ir.m_ParameterSource.push_back(source);
				state.m_Arguments[slot] = AppendInstruction
				(
					ir,
					Op::PARAMETER,
					ValueTypeOf(wantedType),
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
	StepResult LowerInputs(LowerState& state, const NodeKind& nk, u32& textureSlot)
	{
		core::Clear(state.m_Arguments);

		if (!core::SetCount(state.m_Arguments, nk.m_InputCount, INVALID_VALUE))
		{
			return StepResult::OUT_OF_MEMORY;
		}

		CORE_ASSERT(state.m_InputSockets.m_Count == nk.m_InputCount);
		bool areInputsValid = true;

		for (u32 slot = 0; slot < nk.m_InputCount; ++slot)
		{
			const graph::SocketHandle from = LinkedFrom(state, state.m_InputSockets[slot]);

			if (state.m_Catalog.m_NodeOp[nk.m_Kind] == Op::TEXTURE &&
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

			AppendInstruction
			(
				state.m_Ir,
				Op::OUTPUT,
				ValueType::NONE,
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
				DiagnosticCode::MULTIPLE_OUTPUTS,
				node,
				0,
				"more than one MaterialOutput node"
			);
		}
	}

	// Prefer the first linked input with a matching value type, then the first unlinked input of the
	// same type. Nodes with no compatible input (generators, surface shaders) evaluate normally.
	u32 FindBypassValue(const LowerState& state, const NodeKind& nk, ValueType type)
	{
		u32 linkedValue = INVALID_VALUE;
		u32 fallbackInput = INVALID_VALUE;

		for (u32 inputSlot = 0; inputSlot < nk.m_InputCount; ++inputSlot)
		{
			if (state.m_Arguments[inputSlot] == INVALID_VALUE)
			{
				continue;
			}

			if (ValueTypeOf(state.m_Catalog.m_Sockets.m_Type[nk.m_InputBegin + inputSlot]) != type)
			{
				continue;
			}

			const graph::SocketHandle from = LinkedFrom(state, state.m_InputSockets[inputSlot]);

			if (graph::IsValid(state.m_Graph, from))
			{
				linkedValue = state.m_Arguments[inputSlot];
				break;
			}

			if (fallbackInput == INVALID_VALUE)
			{
				fallbackInput = state.m_Arguments[inputSlot];
			}
		}

		if (linkedValue == INVALID_VALUE)
		{
			linkedValue = fallbackInput;
		}

		return linkedValue;
	}

	// Emits the instruction(s) computing one output socket of a node and returns its value.
	u32 EmitOutputValue(LowerState& state, const NodeKind& nk, u32 slot, u32 textureSlot)
	{
		const NodeCatalog& catalog = state.m_Catalog;
		IR& ir = state.m_Ir;
		const u32 row = nk.m_OutputBegin + slot;
		const Op op = catalog.m_Sockets.m_Op[row];
		const ValueType type = ValueTypeOf(catalog.m_Sockets.m_Type[row]);
		const SourceRef source{ .m_Node = nk.m_Node,
								.m_IsOutput = 1,
								.m_Slot = static_cast<u8>(slot) };

		if (op == Op::PASS_THROUGH)
		{
			return state.m_Arguments[0];
		}

		if (op == Op::TEXTURE)
		{
			const u32 scale = AppendInstruction
			(
				ir,
				Op::SPLAT,
				ValueType::F2,
				{ state.m_Arguments[TEXTURE_SCALE_INPUT] },
				0,
				source
			);

			const u32 uv = AppendInstruction
			(
				ir,
				Op::MULTIPLY,
				ValueType::F2,
				{ state.m_Arguments[TEXTURE_UV_INPUT], scale },
				0,
				source
			);

			return AppendInstruction(ir, Op::TEXTURE, type, { uv }, textureSlot, source);
		}

		if (op == Op::ATTRIBUTE)
		{
			return AppendInstruction
			(
				ir,
				Op::ATTRIBUTE,
				type,
				{},
				catalog.m_Sockets.m_Immediate[row],
				source
			);
		}

		if (op == Op::EXTRACT)
		{
			return AppendInstruction
			(
				ir,
				Op::EXTRACT,
				type,
				{ state.m_Arguments[0] },
				catalog.m_Sockets.m_Immediate[row],
				source
			);
		}

		return EmitArgs
		(
			ir,
			op,
			type,
			state.m_Arguments.m_Items,
			nk.m_InputCount,
			catalog.m_Sockets.m_Immediate[row],
			source
		);
	}

	// Lowers every output socket of a node and records its value and type; false when scratch memory runs out.
	bool LowerOutputs(LowerState& state, const NodeKind& nk, u32 textureSlot)
	{
		CORE_ASSERT(state.m_OutputSockets.m_Count == nk.m_OutputCount);
		const bool isNodeBypassed = nk.m_Node.m_Index < state.m_Options.m_IsBypassed.size() &&
			state.m_Options.m_IsBypassed[nk.m_Node.m_Index] != 0;

		for (u32 slot = 0; slot < nk.m_OutputCount; ++slot)
		{
			const u32 row = nk.m_OutputBegin + slot;
			u32 linkedValue = INVALID_VALUE;

			if (isNodeBypassed)
			{
				linkedValue =
					FindBypassValue(state, nk, ValueTypeOf(state.m_Catalog.m_Sockets.m_Type[row]));
			}

			// bypassed with a compatible input: pass it straight through
			if (linkedValue == INVALID_VALUE)
			{
				linkedValue = EmitOutputValue(state, nk, slot, textureSlot);
			}

			const u32 outputIndex = state.m_OutputSockets[slot].m_Index;

			if (state.m_ValueOfOutput.m_Count <= outputIndex &&
				(!core::SetCount(state.m_ValueOfOutput, outputIndex + 1, INVALID_VALUE) ||
				 !core::SetCount(state.m_TypeOfOutput, outputIndex + 1, SocketType::FLOAT)))
			{
				return false;
			}

			state.m_ValueOfOutput[outputIndex] = linkedValue;
			state.m_TypeOfOutput[outputIndex] = state.m_Catalog.m_Sockets.m_Type[row];
		}

		return true;
	}

	// Lowers one node; false when scratch memory runs out (the diagnostic is added by the caller).
	bool LowerNode(LowerState& state, graph::NodeHandle node)
	{
		graph::NodeRecord nodeRecord;
		graph::GetNode(state.m_Graph, node, &nodeRecord);
		const NodeCatalog& catalog = state.m_Catalog;

		if (nodeRecord.m_Type >= catalog.Count())
		{
			AddDiagnostic
			(
				state.m_Diagnostics,
				DiagnosticCode::UNKNOWN_TYPE,
				node,
				0,
				"node kind " + std::to_string(nodeRecord.m_Type) + " is not in the catalogue"
			);

			return true;
		}

		const u32 kind = nodeRecord.m_Type;
		const NodeKind nk{ .m_Node = node,
						   .m_Kind = kind,
						   .m_InputBegin = catalog.m_InputBegin[kind],
						   .m_InputCount = catalog.m_InputCount[kind],
						   .m_OutputBegin = catalog.m_OutputBegin[kind],
						   .m_OutputCount = catalog.m_OutputCount[kind] };

		StepResult step = ResolveSockets(state, nk);

		if (step == StepResult::OK)
		{
			u32 textureSlot = 0;
			step = LowerInputs(state, nk, textureSlot);

			if (step == StepResult::OK && catalog.m_NodeOp[kind] == Op::OUTPUT)
			{
				LowerOutputNode(state, node);
			}
			else if (step == StepResult::OK)
			{
				return LowerOutputs(state, nk, textureSlot);
			}
		}

		return step != StepResult::OUT_OF_MEMORY;
	}
} // namespace

namespace
{
	// ExpectedArgumentCount: the operation takes whatever its type rules say
	constexpr u32 NO_ARGUMENT_COUNT = 0xffffffffu;

	// The number of arguments an operation takes, from the operation and (for a call) its builtin.
	u32 ExpectedArgumentCount(Op op, u32 immediate)
	{
		switch (op)
		{
		case Op::CONSTANT:
		case Op::PARAMETER:
		case Op::ATTRIBUTE: return 0;
		case Op::SPLAT:
		case Op::SATURATE:
		case Op::ABSOLUTE:
		case Op::SQUARE_ROOT:
		case Op::SINE:
		case Op::COSINE:
		case Op::FLOOR:
		case Op::FRACTION:
		case Op::LENGTH:
		case Op::NORMALIZE:
		case Op::EXTRACT:
		case Op::OUTPUT:
		case Op::TEXTURE: return 1;
		case Op::ADD:
		case Op::SUBTRACT:
		case Op::MULTIPLY:
		case Op::DIVIDE:
		case Op::POWER:
		case Op::MINIMUM:
		case Op::MAXIMUM:
		case Op::DOT: return 2;
		case Op::SMOOTH_STEP:
		case Op::MIX:
		case Op::COMBINE_XYZ: return 3;
		case Op::REMAP: return REMAP_ARGUMENT_COUNT;
		case Op::SURFACE: return SURFACE_FIELD_COUNT;
		case Op::CALL:
			// FRESNEL_SCHLICK: ior, normal, view
			return immediate == static_cast<u32>(Builtin::CHECKER) ? 2 : 3;
		default: return NO_ARGUMENT_COUNT;
		}
	}

	// Whether every argument of instruction `i` has the value type `type`.
	bool AllArgumentsHaveType(const IR& ir, u32 i, ValueType type)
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
} // namespace

namespace material
{
	const char* DiagnosticCodeName(DiagnosticCode code)
	{
		static const char* const NAMES[] =
		{
			"UNKNOWN_TYPE",
			"SOCKET_MISMATCH",
			"NO_OUTPUT",
			"MULTIPLE_OUTPUTS",
			"UNLINKED_REQUIRED",
			"TYPE_MISMATCH",
			"CYCLE",
			"INVALID_IR",
			"NOT_CONSTANT",
			"OUT_OF_MEMORY",
			"NON_FINITE_CONSTANT",
		};

		static_assert(
			sizeof(NAMES) / sizeof(NAMES[0]) ==
			static_cast<size_t>(DiagnosticCode::NON_FINITE_CONSTANT) + 1
		);

		return NAMES[static_cast<u32>(code)];
	}

	void SetDefault(SocketDefaults& defaults, graph::SocketHandle socket, Vec4 value)
	{
		if (defaults.m_Value.size() <= socket.m_Index)
		{
			defaults.m_Value.resize(socket.m_Index + 1);
			defaults.m_IsSet.resize(socket.m_Index + 1, 0);
		}

		defaults.m_Value[socket.m_Index] = value;
		defaults.m_IsSet[socket.m_Index] = 1;
	}

	bool Lower(
		graph::Graph& g,
		const NodeCatalog& catalog,
		const SocketDefaults& defaults,
		const LowerOptions& options,
		IR& ir,
		std::vector<Diagnostic>& diagnostics,
		core::Allocator scratch
	)
	{
		ir = IR{};
		const size_t errorsBefore = diagnostics.size();
		std::span<const graph::NodeHandle> order;

		if (graph::TopologicalOrder(g, &order) != graph::Error::NONE)
		{
			AddDiagnostic(diagnostics, DiagnosticCode::CYCLE, {}, 0, "the graph has a cycle");

			return false;
		}

		// Temporaries on `scratch`; the per-node arrays are reused for every node (SetCount per node).
		LowerState state{ .m_Graph = g,
						  .m_Catalog = catalog,
						  .m_Defaults = defaults,
						  .m_Options = options,
						  .m_Ir = ir,
						  .m_Diagnostics = diagnostics,
						  .m_Links = { .m_From = core::Array<graph::SocketHandle>(scratch) },
						  .m_ValueOfOutput = core::Array<u32>(scratch),
						  .m_TypeOfOutput = core::Array<SocketType>(scratch),
						  .m_InputSockets = core::Array<graph::SocketHandle>(scratch),
						  .m_OutputSockets = core::Array<graph::SocketHandle>(scratch),
						  .m_Arguments = core::Array<u32>(scratch) };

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

		if (state.m_OutputNodeCount == 0)
		{
			AddDiagnostic
			(
				diagnostics,
				DiagnosticCode::NO_OUTPUT,
				{},
				0,
				"the material has no MaterialOutput node"
			);
		}

		if (diagnostics.size() == errorsBefore)
		{
			std::string error;

			if (!ValidateIR(ir, &error))
			{
				AddDiagnostic(diagnostics, DiagnosticCode::INVALID_IR, {}, 0, error);
			}
		}

		return diagnostics.size() == errorsBefore;
	}

	static bool IsArithmeticOp(Op op)
	{
		return op == Op::ADD || op == Op::SUBTRACT || op == Op::MULTIPLY || op == Op::DIVIDE ||
			op == Op::POWER || op == Op::MINIMUM || op == Op::MAXIMUM || op == Op::ABSOLUTE ||
			op == Op::SQUARE_ROOT || op == Op::SINE || op == Op::COSINE || op == Op::FLOOR ||
			op == Op::FRACTION || op == Op::SMOOTH_STEP || op == Op::REMAP;
	}

	// Per-op checks for ops whose immediate indexes a table. Returns nullptr when valid.
	static const char* ValidateIndexOp(const IR& ir, u32 i)
	{
		switch (ir.m_Op[i])
		{
		case Op::ATTRIBUTE:
			if (ir.m_Immediate[i] >= static_cast<u32>(Attribute::COUNT))
			{
				return "attribute index out of range";
			}

			break;
		case Op::EXTRACT:
			if (ir.m_Immediate[i] >= ComponentCount(ir.m_Type[Argument(ir, i, 0)]))
			{
				return "component outside the argument's vector";
			}

			break;
		case Op::CONSTANT:
			if (ir.m_Immediate[i] >= ir.m_Constants.size())
			{
				return "constant index out of range";
			}

			break;
		case Op::PARAMETER:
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
	static const char* ValidateArithmeticOp(const IR& ir, u32 i)
	{
		const ValueType type = ir.m_Type[i];
		const bool hasOne = ir.m_ArgumentCount[i] == 1;
		const bool hasTwo = ir.m_ArgumentCount[i] == 2;

		switch (ir.m_Op[i])
		{
		case Op::ADD:
		case Op::SUBTRACT:
		case Op::MULTIPLY:
		case Op::DIVIDE:
		case Op::POWER:
		case Op::MINIMUM:
		case Op::MAXIMUM:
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
		case Op::ABSOLUTE:
		case Op::SQUARE_ROOT:
		case Op::SINE:
		case Op::COSINE:
		case Op::FLOOR:
		case Op::FRACTION:
			if (!hasOne || ir.m_Type[Argument(ir, i, 0)] != type)
			{
				return "needs one argument of the result type";
			}

			break;
		case Op::SMOOTH_STEP:
		case Op::REMAP:
			if (!AllArgumentsHaveType(ir, i, type))
			{
				return "needs arguments of the result type";
			}

			break;
		default: break;
		}

		return nullptr;
	}

	static bool IsValidMixOp(const IR& ir, u32 i)
	{
		if (ir.m_ArgumentCount[i] != 3)
		{
			return false;
		}

		const ValueType type = ir.m_Type[i];
		const bool hasFactor = ir.m_Type[Argument(ir, i, 0)] == ValueType::F1;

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

	static bool IsValidDotOp(const IR& ir, u32 i)
	{
		if (ir.m_ArgumentCount[i] != 2)
		{
			return false;
		}

		if (ir.m_Type[i] != ValueType::F1)
		{
			return false;
		}

		const ValueType firstType = ir.m_Type[Argument(ir, i, 0)];

		if (firstType == ValueType::SURFACE)
		{
			return false;
		}

		const ValueType secondType = ir.m_Type[Argument(ir, i, 1)];

		return firstType == secondType;
	}

	// Per-op checks for vector, texture, surface and output ops. Returns nullptr when valid.
	static const char* ValidateVectorOp(const IR& ir, u32 i)
	{
		const ValueType type = ir.m_Type[i];
		const u32 argumentCount = ir.m_ArgumentCount[i];

		switch (ir.m_Op[i])
		{
		case Op::LENGTH:
			if (argumentCount != 1 || type != ValueType::F1 ||
				ir.m_Type[Argument(ir, i, 0)] == ValueType::SURFACE)
			{
				return "needs one vector argument and an f1 result";
			}

			break;
		case Op::MIX:
			if (!IsValidMixOp(ir, i))
			{
				return "needs (f1 factor, a, b) of the result type";
			}

			break;
		case Op::DOT:
			if (!IsValidDotOp(ir, i))
			{
				return "needs two equal vector arguments and an f1 result";
			}

			break;
		case Op::SPLAT:
			if (argumentCount != 1 || ir.m_Type[Argument(ir, i, 0)] != ValueType::F1)
			{
				return "needs one f1 argument";
			}

			break;
		case Op::SURFACE:
			if (argumentCount != SURFACE_FIELD_COUNT || type != ValueType::SURFACE)
			{
				return "needs the surface fields";
			}

			break;
		case Op::TEXTURE:
			if (argumentCount != 1 || ir.m_Type[Argument(ir, i, 0)] != ValueType::F2 ||
				ir.m_Immediate[i] >= TEXTURE_SLOT_COUNT ||
				(type != ValueType::F3 && type != ValueType::F4))
			{
				return "needs one f2 uv, a slot below TEXTURE_SLOT_COUNT and an f3 / f4 result";
			}

			break;
		case Op::OUTPUT:
			if (argumentCount != 1 || ir.m_Type[Argument(ir, i, 0)] != ValueType::SURFACE)
			{
				return "needs one surface argument";
			}

			break;
		default: break;
		}

		return nullptr;
	}

	// Validates one instruction; returns nullptr when valid, otherwise the failure reason.
	static const char* ValidateInstruction(const IR& ir, u32 i)
	{
		const Op op = ir.m_Op[i];

		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			if (Argument(ir, i, a) >= i)
			{
				return "argument not defined before use";
			}
		}

		// The immediate of a call selects its arity, so it is checked before the arity.
		if (op == Op::CALL && ir.m_Immediate[i] >= static_cast<u32>(Builtin::COUNT))
		{
			return "builtin index out of range";
		}

		if (IsArithmeticOp(op) && ir.m_Type[i] == ValueType::SURFACE)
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

		return ValidateVectorOp(ir, i);
	}

	bool ValidateIR(const IR& ir, std::string* error)
	{
		u32 outputCount = 0;

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (const char* what = ValidateInstruction(ir, i))
			{
				if (error)
				{
					*error = "instruction %" + std::to_string(i) + " (" + OpKeyword(ir.m_Op[i]) +
						"): " + what;
				}

				return false;
			}

			if (ir.m_Op[i] == Op::OUTPUT)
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

	bool CheckFiniteConstants(const IR& ir, std::vector<Diagnostic>& diagnostics)
	{
		const auto isFinite = [](const Vec4& value)
		{
			return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) &&
				std::isfinite(value.w);
		};

		const size_t errorsBefore = diagnostics.size();

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (ir.m_Op[i] == Op::CONSTANT && !isFinite(ir.m_Constants[ir.m_Immediate[i]]))
			{
				// An output slot is reported as slot 0: the diagnostic's slot is an input slot, and the node is what matters.
				AddDiagnostic
				(
					diagnostics,
					DiagnosticCode::NON_FINITE_CONSTANT,
					ir.m_Source[i].m_Node,
					ir.m_Source[i].m_IsOutput ? 0 : ir.m_Source[i].m_Slot,
					"the value is infinite or not a number (for example 0 raised to a negative power)"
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
					DiagnosticCode::NON_FINITE_CONSTANT,
					ir.m_ParameterSource[p].m_Node,
					ir.m_ParameterSource[p].m_Slot,
					"this input holds a value that is infinite or not a number"
				);
			}
		}

		return diagnostics.size() == errorsBefore;
	}

	// Replaces instruction i by a constant when it is pure arithmetic over constant arguments.
	static void FoldIfConstant(IR& ir, u32 i, OptimizeStats& stats)
	{
		const Op op = ir.m_Op[i];
		const bool isFoldable = op != Op::CONSTANT && op != Op::PARAMETER && op != Op::ATTRIBUTE &&
			op != Op::SURFACE && op != Op::OUTPUT && op != Op::TEXTURE && ir.m_ArgumentCount[i] > 0;
		bool areArgumentsConstant = isFoldable;

		for (u32 a = 0; a < ir.m_ArgumentCount[i] && areArgumentsConstant; ++a)
		{
			areArgumentsConstant = ir.m_Op[Argument(ir, i, a)] == Op::CONSTANT;
		}

		if (!areArgumentsConstant)
		{
			return;
		}

		Vec4 args[SURFACE_FIELD_COUNT];

		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			args[a] = ir.m_Constants[ir.m_Immediate[Argument(ir, i, a)]];
		}

		ir.m_Constants.push_back
		(
			EvaluateOp(op, ir.m_Type[i], ir.m_Immediate[i], args, ir.m_ArgumentCount[i])
		);

		ir.m_Op[i] = Op::CONSTANT;
		ir.m_Immediate[i] = static_cast<u32>(ir.m_Constants.size() - 1);
		ir.m_ArgumentCount[i] = 0;
		++stats.m_Folded;
	}

	// Builds the common-subexpression key: op, type, immediate (constant value for CONSTANT) and arguments.
	static void BuildCSEKey(const IR& ir, u32 i, std::string& key)
	{
		key.assign(reinterpret_cast<const char*>(&ir.m_Op[i]), 1);
		key.append(reinterpret_cast<const char*>(&ir.m_Type[i]), 1);

		if (ir.m_Op[i] == Op::CONSTANT)
		{
			key.append
			(
				reinterpret_cast<const char*>(&ir.m_Constants[ir.m_Immediate[i]]),
				sizeof(Vec4)
			);
		}
		else
		{
			key.append(reinterpret_cast<const char*>(&ir.m_Immediate[i]), sizeof(u32));
		}

		for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
		{
			const u32 arg = Argument(ir, i, a);
			key.append(reinterpret_cast<const char*>(&arg), sizeof(u32));
		}
	}

	// DCE: live = reachable from OUTPUT.
	static void MarkLiveInstructions(const IR& ir, core::Array<u8>& live)
	{
		for (u32 i = ir.Count(); i-- > 0;)
		{
			if (ir.m_Op[i] == Op::OUTPUT)
			{
				live[i] = 1;
			}

			if (live[i])
			{
				for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
				{
					live[Argument(ir, i, a)] = 1;
				}
			}
		}
	}

	// Copies the live instructions of ir into out, compacting values, constants and parameter slots.
	static void CompactLiveInstructions(
		const IR& ir,
		const core::Array<u8>& live,
		core::Array<u32>& newId,
		core::Array<u32>& newParameterSlot,
		IR& out,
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

			u32 immediate = ir.m_Immediate[i];

			if (ir.m_Op[i] == Op::CONSTANT)
			{
				out.m_Constants.push_back(ir.m_Constants[immediate]);
				immediate = static_cast<u32>(out.m_Constants.size() - 1);
			}
			else if (ir.m_Op[i] == Op::PARAMETER)
			{
				if (newParameterSlot[immediate] == INVALID_VALUE)
				{
					newParameterSlot[immediate] = static_cast<u32>(out.m_Parameters.size());
					out.m_Parameters.push_back(ir.m_Parameters[immediate]);
					out.m_ParameterSource.push_back(ir.m_ParameterSource[immediate]);
				}

				immediate = newParameterSlot[immediate];
			}

			u32 args[SURFACE_FIELD_COUNT];

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				args[a] = newId[Argument(ir, i, a)];
			}

			newId[i] = EmitArgs
			(
				out,
				ir.m_Op[i],
				ir.m_Type[i],
				args,
				ir.m_ArgumentCount[i],
				immediate,
				ir.m_Source[i]
			);
		}
	}

	OptimizeStats Optimize(IR& ir, core::Allocator scratch)
	{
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

		const bool hasNewId = core::SetCount(newId, count, INVALID_VALUE);

		if (!hasNewId)
		{
			return stats;
		}

		const bool hasNewParameterSlot =
			core::SetCount(newParameterSlot, ir.m_Parameters.size(), INVALID_VALUE);

		if (!hasNewParameterSlot)
		{
			return stats;
		}

		core::FlatMap<std::string, u32, core::StringHash> seen;
		seen.Reserve(count);
		std::string key;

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
			if (ir.m_Op[i] == Op::OUTPUT || ir.m_Op[i] == Op::PARAMETER)
			{
				continue; // parameters are separate edit slots even with equal values
			}

			BuildCSEKey(ir, i, key);

			if (const u32* existing = seen.Find(std::string_view(key)))
			{
				remap[i] = *existing;
				++stats.m_Merged;
			}
			else
			{
				seen.FindOrInsert(key) = i;
			}
		}

		MarkLiveInstructions(ir, live);

		IR out;
		out.m_Op.reserve(count);
		CompactLiveInstructions(ir, live, newId, newParameterSlot, out, stats);

		stats.m_ParametersRemoved =
			static_cast<u32>(ir.m_Parameters.size() - out.m_Parameters.size());

		ir = std::move(out);

		return stats;
	}

	// Splat, power and the minimum / maximum ops.
	static Vec4 EvaluateBinaryMathOp(Op op, const Vec4* arguments)
	{
		Vec4 result;

		switch (op)
		{
		case Op::SPLAT:
			result =
			{ .x = arguments[0].x,
					   .y = arguments[0].x,
					   .z = arguments[0].x,
					   .w = arguments[0].x };

			break;
		case Op::POWER:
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
		case Op::MINIMUM:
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
		case Op::MAXIMUM:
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
	static Vec4 EvaluateBinaryOp(Op op, const Vec4* arguments)
	{
		Vec4 result;

		switch (op)
		{
		case Op::ADD:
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
		case Op::SUBTRACT:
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
		case Op::MULTIPLY:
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
		case Op::DIVIDE:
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
	static Vec4 EvaluateUnaryOp(Op op, const Vec4* arguments)
	{
		Vec4 result;

		switch (op)
		{
		case Op::SATURATE:
			result =
			{ .x = Saturate(arguments[0].x),
					   .y = Saturate(arguments[0].y),
					   .z = Saturate(arguments[0].z),
					   .w = Saturate(arguments[0].w) };

			break;
		case Op::ABSOLUTE:
			result = PerComponent
			(
				arguments[0],
				[](f32 x)
				{
					return std::fabs(x);
				}
			);

			break;
		case Op::SQUARE_ROOT: result = PerComponent(arguments[0], SquareRootOrZero); break;
		case Op::SINE:
			result = PerComponent
			(
				arguments[0],
				[](f32 x)
				{
					return std::sin(x);
				}
			);

			break;
		case Op::COSINE:
			result = PerComponent
			(
				arguments[0],
				[](f32 x)
				{
					return std::cos(x);
				}
			);

			break;
		case Op::FLOOR:
			result = PerComponent
			(
				arguments[0],
				[](f32 x)
				{
					return std::floor(x);
				}
			);

			break;
		case Op::FRACTION: result = PerComponent(arguments[0], Fraction); break;
		default: break;
		}

		return result;
	}

	// The interpolation and range-mapping ops.
	static Vec4 EvaluateRangeOp(Op op, const Vec4* arguments)
	{
		Vec4 result;

		switch (op)
		{
		case Op::SMOOTH_STEP:
			for (u32 i = 0; i < 4; ++i)
			{
				const f32 value = Component(arguments[0], i);
				const f32 low = Component(arguments[1], i);
				const f32 high = Component(arguments[2], i);
				SetComponent(result, i, SmoothStep(value, low, high));
			}

			break;
		case Op::REMAP:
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
		case Op::MIX:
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
	static Vec4 EvaluateVectorOp(Op op, u32 immediate, const Vec4* arguments)
	{
		Vec4 result;

		switch (op)
		{
		case Op::DOT:
			result =
			{
				.x = Dot4(arguments[0], arguments[1]),
				.y = 0.0f,
				.z = 0.0f,
				.w = 0.0f,
			};

			break;
		case Op::LENGTH:
			result =
			{ .x = std::sqrt(Dot4(arguments[0], arguments[0])),
					   .y = 0.0f,
					   .z = 0.0f,
					   .w = 0.0f };

			break;
		case Op::NORMALIZE:
		{
			const f32 length = std::sqrt(Dot4(arguments[0], arguments[0]));
			result = length > 0.0f ? Vec4{ .x = arguments[0].x / length,
										   .y = arguments[0].y / length,
										   .z = arguments[0].z / length,
										   .w = arguments[0].w / length }
								   : Vec4{};
			break;
		}
		case Op::COMBINE_XYZ:
			result =
			{
				.x = arguments[0].x,
				.y = arguments[1].x,
				.z = arguments[2].x,
				.w = 0.0f,
			};

			break;
		case Op::EXTRACT:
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
	static Vec4 EvaluateCallOp(u32 immediate, const Vec4* arguments)
	{
		Vec4 result;

		if (immediate == static_cast<u32>(Builtin::CHECKER))
		{
			const f32 scale = arguments[1].x;
			const f32 sum = std::floor(arguments[0].x * scale) + std::floor(arguments[0].y * scale);

			const f32 c =
				(sum - 2.0f * std::floor(sum * 0.5f)) > 0.5f ? CHECKER_LIGHT : CHECKER_DARK;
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
			{ .x = f0 + (1.0f - f0) * (oneMinusCos2 * oneMinusCos2 * oneMinusCos),
					   .y = 0.0f,
					   .z = 0.0f,
					   .w = 0.0f };
		}

		return result;
	}

	Vec4 EvaluateOp(
		Op op,
		ValueType type,
		u32 immediate,
		const Vec4* arguments,
		u32 /*argCount: each op knows its arity*/
	)
	{
		Vec4 result;

		switch (op)
		{
		case Op::ADD:
		case Op::SUBTRACT:
		case Op::MULTIPLY:
		case Op::DIVIDE: result = EvaluateBinaryOp(op, arguments); break;
		case Op::SPLAT:
		case Op::POWER:
		case Op::MINIMUM:
		case Op::MAXIMUM: result = EvaluateBinaryMathOp(op, arguments); break;
		case Op::SATURATE:
		case Op::ABSOLUTE:
		case Op::SQUARE_ROOT:
		case Op::SINE:
		case Op::COSINE:
		case Op::FLOOR:
		case Op::FRACTION: result = EvaluateUnaryOp(op, arguments); break;
		case Op::SMOOTH_STEP:
		case Op::REMAP:
		case Op::MIX: result = EvaluateRangeOp(op, arguments); break;
		case Op::DOT:
		case Op::LENGTH:
		case Op::NORMALIZE:
		case Op::COMBINE_XYZ:
		case Op::EXTRACT: result = EvaluateVectorOp(op, immediate, arguments); break;
		case Op::CALL: result = EvaluateCallOp(immediate, arguments); break;
		default: break;
		}

		return MaskToType(result, type);
	}

	Vec4 SampleTexture(const RGBA8Image& texture, f32 u, f32 v)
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
		const f32 tu = u * static_cast<f32>(w) - TEXEL_CENTER;
		const f32 tv = v * static_cast<f32>(h) - TEXEL_CENTER;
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

	void Interpret(
		const IR& ir,
		const MaterialInputs& inputs,
		const std::vector<Vec4>& params,
		std::vector<Vec4>& values,
		MaterialSurface* surface
	)
	{
		const std::vector<Vec4>& parameterValues = params.empty() ? ir.m_Parameters : params;
		values.assign(ir.Count(), Vec4{});
		Vec4 args[SURFACE_FIELD_COUNT];

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			const Op op = ir.m_Op[i];
			const ValueType type = ir.m_Type[i];

			switch (op)
			{
			case Op::CONSTANT: values[i] = ir.m_Constants[ir.m_Immediate[i]]; break;
			case Op::PARAMETER:
				values[i] = MaskToType
				(
					ir.m_Immediate[i] < parameterValues.size() ? parameterValues[ir.m_Immediate[i]]
															   : Vec4{},
					type
				);

				break;
			case Op::ATTRIBUTE:
			{
				const Attribute attribute = static_cast<Attribute>(ir.m_Immediate[i]);
				const Vec4& v = attribute == Attribute::UV ? inputs.m_Uv
					: attribute == Attribute::NORMAL       ? inputs.m_Normal
					: attribute == Attribute::POSITION     ? inputs.m_Position
														   : inputs.m_ViewDirection;
				values[i] = MaskToType(v, type);
				break;
			}
			case Op::TEXTURE:
			{
				const Vec4& uv = values[Argument(ir, i, 0)];
				const RGBA8Image white{};
				const RGBA8Image& texture =
					inputs.m_Textures ? inputs.m_Textures[ir.m_Immediate[i]] : white;
				values[i] = MaskToType(SampleTexture(texture, uv.x, uv.y), type);
				break;
			}
			case Op::SURFACE:
			case Op::OUTPUT: break; // records, not values
			default:
				for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
				{
					args[a] = values[Argument(ir, i, a)];
				}

				values[i] = EvaluateOp(op, type, ir.m_Immediate[i], args, ir.m_ArgumentCount[i]);
				break;
			}

			if (op == Op::OUTPUT && surface)
			{
				const u32 surfaceValue = Argument(ir, i, 0);
				auto field = [&](SurfaceField f)
				{
					return values[Argument(ir, surfaceValue, static_cast<u32>(f))];
				};

				surface->m_BaseColor = field(SurfaceField::BASE_COLOR);
				surface->m_BaseMetalness = field(SurfaceField::BASE_METALNESS).x;
				surface->m_SpecularRoughness = field(SurfaceField::SPECULAR_ROUGHNESS).x;
				surface->m_SpecularIor = field(SurfaceField::SPECULAR_IOR).x;
				surface->m_EmissionColor = field(SurfaceField::EMISSION_COLOR);
				surface->m_GeometryNormal = field(SurfaceField::GEOMETRY_NORMAL);
				surface->m_GeometryOpacity = field(SurfaceField::GEOMETRY_OPACITY).x;
			}
		}
	}
} // namespace material
