// Source/Material/NodeCatalog.cpp
// Builds the Catalogue from the typed NodeRecord rows metagen generated from Nodes/*.meta (NodeRecord.h); every problem is one
// error line. The rows are already typed (ops, socket types, attributes and builtins are enumerators), so this reads structs, not text.
#include "Material/NodeCatalog.h"

#include <cstring>

#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_material);

namespace
{
	using material::Attribute;
	using material::Builtin;
	using material::DefaultType;
	using material::MaterialXForm;
	using material::NameRecord;
	using material::NodeCatalog;
	using material::NodeRecord;
	using material::Op;
	using material::OpRecord;
	using material::REMAP_ARGUMENT_COUNT;
	using material::SocketRecord;
	using material::SocketTable;
	using material::SocketType;
	using material::SURFACE_FIELD_COUNT;

	const char* const SOCKET_TYPE_NAMES[] = { "float", "vec2", "vec3", "color", "surface" };
	static_assert(
		sizeof(SOCKET_TYPE_NAMES) / sizeof(SOCKET_TYPE_NAMES[0]) ==
		static_cast<size_t>(SocketType::COUNT)
	);

	void ReportRecordError(
		std::string* errors,
		const NodeRecord& record,
		const std::string& message
	)
	{
		if (errors)
		{
			*errors += std::string(record.m_SourceFile) + ":" + std::to_string(record.m_Line) +
				": node " + record.m_Name + ": " + message + "\n";
		}
	}

	// Appends the sockets of one list; returns false (with an error) on a missing type or an output default.
	bool AddSockets(
		NodeCatalog& catalog,
		const NodeRecord& record,
		std::span<const SocketRecord> list,
		bool isInputList,
		std::string* errors
	)
	{
		SocketTable& sockets = catalog.m_Sockets;

		for (const SocketRecord& item : list)
		{
			if (item.m_Type == SocketType::COUNT)
			{
				ReportRecordError
				(
					errors,
					record,
					std::string("socket '") + item.m_Name + "' has no type"
				);

				return false;
			}

			const bool hasAttributeDefault = item.m_DefaultAttribute != Attribute::COUNT;

			if (!isInputList && (hasAttributeDefault || item.m_DefaultValue != 0.0f))
			{
				ReportRecordError
				(
					errors,
					record,
					std::string("output '") + item.m_Name + "' cannot have a default"
				);

				return false;
			}

			if (item.m_Type == SocketType::SURFACE &&
				(hasAttributeDefault || item.m_DefaultValue != 0.0f))
			{
				ReportRecordError
				(
					errors,
					record,
					std::string("bad default for socket '") + item.m_Name + "'"
				);

				return false;
			}

			DefaultType defaultType = DefaultType::VALUE;

			if (hasAttributeDefault)
			{
				defaultType = DefaultType::ATTRIBUTE;
			}
			else if (item.m_Type == SocketType::SURFACE)
			{
				defaultType = DefaultType::LINK_REQUIRED;
			}

			sockets.m_Name.emplace_back(item.m_Name);
			sockets.m_Type.push_back(item.m_Type);
			sockets.m_DefaultType.push_back(defaultType);
			sockets.m_Default.push_back({ .x = item.m_DefaultValue,
										  .y = item.m_DefaultValue,
										  .z = item.m_DefaultValue,
										  .w = item.m_DefaultValue });

			sockets.m_Attribute.push_back
			(
				hasAttributeDefault ? item.m_DefaultAttribute : Attribute::UV
			);

			sockets.m_Op.push_back(Op::PASS_THROUGH);
			sockets.m_Immediate.push_back(0);
			sockets.m_MaterialXName.emplace_back();
		}

		return true;
	}

	// Stores the MaterialX name of each listed socket within [begin, begin + count); an entry that names no socket is
	// reported (with `listKey`, the meta key it came from) and false is returned.
	bool AssignMaterialXNames(
		NodeCatalog& catalog,
		const NodeRecord& record,
		std::span<const NameRecord> list,
		const char* listKey,
		u32 begin,
		u32 count,
		std::string* errors
	)
	{
		for (const NameRecord& item : list)
		{
			bool isFound = false;

			for (u32 s = begin; s < begin + count; ++s)
			{
				if (catalog.m_Sockets.m_Name[s] == item.m_Name)
				{
					catalog.m_Sockets.m_MaterialXName[s] = item.m_Text;
					isFound = true;
				}
			}

			if (!isFound)
			{
				ReportRecordError
				(
					errors,
					record,
					std::string(listKey) + " names unknown socket '" + item.m_Name + "'"
				);

				return false;
			}
		}

		return true;
	}

	// Checks that every input socket in [begin, begin + count) got a MaterialX name; reports the first one without.
	bool RequireAllInputsNamed(
		const NodeCatalog& catalog,
		const NodeRecord& record,
		u32 begin,
		u32 count,
		std::string* errors
	)
	{
		for (u32 s = begin; s < begin + count; ++s)
		{
			if (catalog.m_Sockets.m_MaterialXName[s].empty())
			{
				ReportRecordError
				(
					errors,
					record,
					"`mtlx_inputs` must name input '" + catalog.m_Sockets.m_Name[s] + "'"
				);

				return false;
			}
		}

		return true;
	}

	// Applies the `mtlx*` entries of a record: category, type, form and the per-socket MaterialX names (see Nodes/*.meta).
	bool AddMaterialX(
		NodeCatalog& catalog,
		const NodeRecord& record,
		u32 inputBegin,
		u32 inputCount,
		u32 outputBegin,
		u32 outputCount,
		std::string* errors
	)
	{
		const MaterialXForm form =
			record.m_MaterialXCategory[0] != '\0'
			? record.m_MaterialXForm
			: MaterialXForm::NONE;

		if (record.m_MaterialXCategory[0] != '\0' &&
			(form == MaterialXForm::NONE || record.m_MaterialXType[0] == '\0'))
		{
			ReportRecordError
			(
				errors,
				record,
				"`mtlx` needs `mtlx_form` (constant, direct, ...) and `mtlx_type`"
			);

			return false;
		}

		const std::span<const NameRecord> lists[2] =
		{ record.m_MaterialXInputs,
													   record.m_MaterialXOutputs };

		const char* const listKeys[2] = { "mtlx_inputs", "mtlx_outputs" };
		const u32 begins[2] = { inputBegin, outputBegin };
		const u32 counts[2] = { inputCount, outputCount };

		for (u32 pass = 0; pass < 2; ++pass)
		{
			if (!AssignMaterialXNames
				(
					catalog,
					record,
					lists[pass],
					listKeys[pass],
					begins[pass],
					counts[pass],
					errors
				))
			{
				return false;
			}

			if (pass == 0 &&
				(form == MaterialXForm::DIRECT || form == MaterialXForm::SURFACE) &&
				!RequireAllInputsNamed(catalog, record, begins[pass], counts[pass], errors))
			{
				return false;
			}
		}

		catalog.m_MaterialXCategory.emplace_back(record.m_MaterialXCategory);
		catalog.m_MaterialXType.emplace_back(record.m_MaterialXType);
		catalog.m_MaterialXForm.push_back(form);

		return true;
	}

	// One op for the node, or one per output (`ops: [...]`). False (with an error) when the record names neither.
	static bool ResolveNodeOps(
		const NodeRecord& record,
		u32 outputCount,
		std::vector<OpRecord>& ops,
		std::string* errors
	)
	{
		if (!record.m_Ops.empty())
		{
			ops.assign(record.m_Ops.begin(), record.m_Ops.end());

			if (ops.size() != outputCount)
			{
				ReportRecordError(errors, record, "`ops` needs one op per output");

				return false;
			}
		}
		else
		{
			if (record.m_Op.m_Op == Op::COUNT)
			{
				ReportRecordError(errors, record, "missing op (`op: ADD`, `ops: [...]`)");

				return false;
			}

			ops.assign(outputCount > 0 ? outputCount : 1, record.m_Op);
		}

		return true;
	}

	// The immediate the node's op carries (attribute or builtin id; 0 for other ops). False (with an error) when the
	// record lacks what the op needs.
	static bool ResolveNodeImmediate(
		const NodeRecord& record,
		Op nodeOp,
		u32& immediate,
		std::string* errors
	)
	{
		immediate = 0;

		if (nodeOp == Op::ATTRIBUTE)
		{
			if (record.m_Attribute == Attribute::COUNT)
			{
				ReportRecordError
				(
					errors,
					record,
					"op ATTRIBUTE needs `attr: UV|NORMAL|POSITION|VIEW_DIRECTION`"
				);

				return false;
			}

			immediate = static_cast<u32>(record.m_Attribute);
		}
		else if (nodeOp == Op::CALL)
		{
			if (record.m_Builtin == Builtin::COUNT || record.m_Hlsl[0] == '\0')
			{
				ReportRecordError
				(
					errors,
					record,
					"op CALL needs `cpu:` naming a builtin (CHECKER, FRESNEL_SCHLICK) and `hlsl:`"
				);

				return false;
			}

			immediate = static_cast<u32>(record.m_Builtin);
		}

		return true;
	}

	// Shape checks per op: the lowering relies on them.
	static bool IsNodeShapeValid(
		const NodeCatalog& catalog,
		Op nodeOp,
		u32 inputBegin,
		u32 inputCount,
		u32 outputBegin,
		u32 outputCount
	)
	{
		const SocketType* types = catalog.m_Sockets.m_Type.data();
		bool isShapeValid = true;

		switch (nodeOp)
		{
		case Op::OUTPUT:
			isShapeValid =
				inputCount == 1 && outputCount == 0 && types[inputBegin] == SocketType::SURFACE;
			break;
		case Op::SURFACE:
			isShapeValid = inputCount == SURFACE_FIELD_COUNT && outputCount == 1 &&
				types[outputBegin] == SocketType::SURFACE;
			break;
		case Op::ATTRIBUTE: isShapeValid = inputCount == 0 && outputCount == 1; break;
		case Op::PASS_THROUGH: isShapeValid = inputCount == 1 && outputCount == 1; break;
		case Op::MIX:
			isShapeValid =
				inputCount == 3 && outputCount == 1 && types[inputBegin] == SocketType::FLOAT;
			break;
		case Op::SMOOTH_STEP:
		case Op::COMBINE_XYZ: isShapeValid = inputCount == 3 && outputCount == 1; break;
		case Op::REMAP:
			isShapeValid = inputCount == REMAP_ARGUMENT_COUNT && outputCount == 1;
			break;
		case Op::SATURATE:
		case Op::ABSOLUTE:
		case Op::SQUARE_ROOT:
		case Op::SINE:
		case Op::COSINE:
		case Op::FLOOR:
		case Op::FRACTION:
		case Op::LENGTH:
		case Op::NORMALIZE: isShapeValid = inputCount == 1 && outputCount == 1; break;
		case Op::EXTRACT: isShapeValid = inputCount == 1; break;
		case Op::CALL: isShapeValid = outputCount == 1; break;
		case Op::TEXTURE: // (uv, scale, slot) -> colour; Lower reads the slot as an immediate
			isShapeValid = inputCount == 3 && outputCount == 1 &&
				types[inputBegin] == SocketType::VEC2 &&
				types[inputBegin + 1] == SocketType::FLOAT &&
				types[inputBegin + 2] == SocketType::FLOAT &&
				types[outputBegin] == SocketType::COLOR;
			break;
		default: isShapeValid = inputCount == 2 && outputCount == 1; break;
		}

		return isShapeValid;
	}

	bool AddNodeType(NodeCatalog& catalog, const NodeRecord& record, std::string* errors)
	{
		const u32 inputBegin = static_cast<u32>(catalog.m_Sockets.m_Name.size());

		if (!AddSockets(catalog, record, record.m_Inputs, true, errors))
		{
			return false;
		}

		const u32 outputBegin = static_cast<u32>(catalog.m_Sockets.m_Name.size());

		if (!AddSockets(catalog, record, record.m_Outputs, false, errors))
		{
			return false;
		}

		const u32 outputEnd = static_cast<u32>(catalog.m_Sockets.m_Name.size());
		const u32 inputCount = outputBegin - inputBegin;
		const u32 outputCount = outputEnd - outputBegin;

		std::vector<OpRecord> ops;

		if (!ResolveNodeOps(record, outputCount, ops, errors))
		{
			return false;
		}

		u32 immediate = 0;
		const Op nodeOp = ops[0].m_Op;

		if (!ResolveNodeImmediate(record, nodeOp, immediate, errors))
		{
			return false;
		}

		if (!IsNodeShapeValid(catalog, nodeOp, inputBegin, inputCount, outputBegin, outputCount))
		{
			ReportRecordError
			(
				errors,
				record,
				std::string("socket count or types do not fit op '") + OpKeyword(nodeOp) + "'"
			);

			return false;
		}

		for (u32 i = 0; i < outputCount; ++i)
		{
			catalog.m_Sockets.m_Op[outputBegin + i] = ops[i].m_Op;
			catalog.m_Sockets.m_Immediate[outputBegin + i] =
				ops[i].m_Op == Op::EXTRACT ? ops[i].m_Immediate : immediate;
		}

		if (!AddMaterialX
			(
				catalog,
				record,
				inputBegin,
				inputCount,
				outputBegin,
				outputCount,
				errors
			))
		{
			return false;
		}

		catalog.m_Name.emplace_back(record.m_Name);
		catalog.m_Category.emplace_back(record.m_Category);
		catalog.m_Description.emplace_back(record.m_Description);
		catalog.m_InputBegin.push_back(inputBegin);
		catalog.m_InputCount.push_back(inputCount);
		catalog.m_OutputBegin.push_back(outputBegin);
		catalog.m_OutputCount.push_back(outputCount);
		catalog.m_NodeOp.push_back(nodeOp);

		return true;
	}
} // namespace

namespace material
{
	bool RegisterNodeRecords(reflect::Registry& registry)
	{
		MetaRegister_prismlab_material(registry);

		return true;
	}

	bool BuildNodeCatalog(const reflect::Registry& registry, NodeCatalog& out, std::string* errors)
	{
		out = NodeCatalog{};
		bool ok = true;

		for (const std::span<const NodeRecord>& table :
			 reflect::FindTypedRecords<NodeRecord>(registry, "node"))
		{
			for (const NodeRecord& record : table)
			{
				if (FindNodeType(out, record.m_Name) != INVALID_TYPE)
				{
					ReportRecordError(errors, record, "defined twice");
					ok = false;
					continue;
				}

				const size_t socketsBefore = out.m_Sockets.m_Name.size();

				if (!AddNodeType(out, record, errors))
				{
					ok = false;
					// Drop the half-added sockets so the tables stay consistent.
					SocketTable& s = out.m_Sockets;
					s.m_Name.resize(socketsBefore);
					s.m_Type.resize(socketsBefore);
					s.m_DefaultType.resize(socketsBefore);
					s.m_Default.resize(socketsBefore);
					s.m_Attribute.resize(socketsBefore);
					s.m_Op.resize(socketsBefore);
					s.m_Immediate.resize(socketsBefore);
					s.m_MaterialXName.resize(socketsBefore);
				}
			}
		}

		if (out.Count() == 0)
		{
			if (errors)
			{
				*errors += "no @node records registered (is MetaRegister_<target> called?)\n";
			}

			ok = false;
		}

		return ok;
	}

	u32 FindNodeType(const NodeCatalog& catalogue, std::string_view name)
	{
		for (u32 i = 0; i < catalogue.Count(); ++i)
		{
			if (catalogue.m_Name[i] == name)
			{
				return i;
			}
		}

		return INVALID_TYPE;
	}

	ValueType ValueTypeOf(SocketType type)
	{
		switch (type)
		{
		case SocketType::FLOAT: return ValueType::F1;
		case SocketType::VEC2: return ValueType::F2;
		case SocketType::VEC3:
		case SocketType::COLOR: return ValueType::F3;
		case SocketType::SURFACE: return ValueType::SURFACE;
		default: return ValueType::NONE;
		}
	}

	const char* SocketTypeName(SocketType type)
	{
		return type < SocketType::COUNT ? SOCKET_TYPE_NAMES[static_cast<u32>(type)] : "?";
	}

	graph::Error AddMaterialNode(
		graph::Graph& graph,
		const NodeCatalog& catalogue,
		u32 kind,
		graph::NodeHandle* outNode
	)
	{
		if (kind >= catalogue.Count())
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		std::vector<graph::SocketTypeID> inputs;
		std::vector<graph::SocketTypeID> outputs;

		for (u32 i = 0; i < catalogue.m_InputCount[kind]; ++i)
		{
			inputs.push_back(static_cast<graph::SocketTypeID>
			(
				catalogue.m_Sockets.m_Type[catalogue.m_InputBegin[kind] + i]
			));
		}

		for (u32 i = 0; i < catalogue.m_OutputCount[kind]; ++i)
		{
			outputs.push_back(static_cast<graph::SocketTypeID>
			(
				catalogue.m_Sockets.m_Type[catalogue.m_OutputBegin[kind] + i]
			));
		}

		return graph::AddNode
		(
			graph,
			{
				.m_Type = kind,
				.m_InputTypes = inputs,
				.m_OutputTypes = outputs,
			},
			outNode
		);
	}

	graph::TypeRules MakeTypeRules()
	{
		graph::TypeRules rules = graph::MakeTypeRules(static_cast<u32>(SocketType::COUNT));
		auto allow = [&](SocketType from, SocketType to)
		{
			graph::AllowTypeConversion
			(
				rules,
				static_cast<graph::SocketTypeID>(from),
				static_cast<graph::SocketTypeID>(to)
			);
		};

		allow(SocketType::FLOAT, SocketType::VEC2);
		allow(SocketType::FLOAT, SocketType::VEC3);
		allow(SocketType::FLOAT, SocketType::COLOR);
		allow(SocketType::COLOR, SocketType::VEC3);
		allow(SocketType::VEC3, SocketType::COLOR);

		return rules;
	}
} // namespace material
