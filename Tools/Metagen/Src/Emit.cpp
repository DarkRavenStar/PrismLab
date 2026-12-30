// Tools/Metagen/Src/Emit.cpp
// Writes the generated C++ for one parsed file and the per-target registry file.
//
// Types:
//   - Generated code never spells a field's C++ type.
//   - Sizes, counts and vector ops come from decltype/sizeof on the member.
//   - So a type name written relative to a namespace inside the header still compiles here at global scope.
//
// Output lines:
//   - Every `writer << ...;` statement below writes at most one generated line and ends it with "\n".
//   - So the shape of the output can be read straight from the source.
#include <cstdio>
#include <set>

#include "Metagen.h"

namespace metagen
{
	namespace
	{
		std::string Quote(std::string_view text)
		{
			std::string out = "\"";

			for (char character : text)
			{
				switch (character)
				{
					case '"': out += "\\\""; break;
					case '\\': out += "\\\\"; break;
					case '\n': out += "\\n"; break;
					case '\t': out += "\\t"; break;
					default:
						if (static_cast<unsigned char>(character) < 0x20)
						{
							char buffer[8];
							std::snprintf(buffer, sizeof(buffer), "\\x%02x", static_cast<unsigned char>(character));

							out += buffer;
						}
						else
						{
							out.push_back(character);
						}
				}
			}

			out.push_back('"');

			return out;
		}

		// The character that a backslash and `code` stand for, or 0 for a code that is kept as written (`\x41`, `\u00e9`).
		char EscapedCharacter(char code)
		{
			switch (code)
			{
				case '"':
				case '\'':
				case '\\': return code;
				case 'n': return '\n';
				case 't': return '\t';
				default: return '\0';
			}
		}

		// Attribute values written as string literals lose their quotes: `tooltip = "Scale"` stores `Scale`. As in C++, literals
		// side by side are one text and `\"` is a quote. Any other value is stored as it is written.
		std::string AttributeValue(const std::string& value)
		{
			std::string text;
			bool isInLiteral = false;

			for (size_t index = 0; index < value.size(); ++index)
			{
				const char character = value[index];

				if (character == '"')
				{
					isInLiteral = !isInLiteral;
					continue;
				}

				if (!isInLiteral)
				{
					if (character == ' ')
					{
						continue;
					}

					return value;
				}

				const char next = index + 1 < value.size() ? value[index + 1] : '\0';
				const char escaped = character == '\\' ? EscapedCharacter(next) : '\0';

				if (escaped != '\0')
				{
					text.push_back(escaped);
					++index;
					continue;
				}

				text.push_back(character);
			}

			return text;
		}

		std::string Hex64(uint64_t value)
		{
			char buffer[24];
			std::snprintf(buffer, sizeof(buffer), "0x%016llxull", static_cast<unsigned long long>(value));

			return buffer;
		}

		uint32_t FieldFlagsOf(const FieldDeclaration& field)
		{
			uint32_t flags = 0;

			for (const Attribute& attribute : field.m_Attributes)
			{
				if (attribute.m_Key == "transient")
				{
					flags |= 1u; // reflect::field_flags::TRANSIENT
				}
			}

			return flags;
		}

		const char* ContainerName(ContainerType container)
		{
			switch (container)
			{
				case ContainerType::ARRAY: return "reflect::ContainerType::ARRAY";
				case ContainerType::VECTOR: return "reflect::ContainerType::VECTOR";
				default: return "reflect::ContainerType::NONE";
			}
		}

		struct Writer
		{
			std::string m_Out;

			Writer& operator<<(std::string_view text)
			{
				m_Out.append(text);

				return *this;
			}

			Writer& operator<<(uint64_t value)
			{
				m_Out += std::to_string(value);

				return *this;
			}
		};

		// `{ "key", "value" }, ` for each attribute: the items of one initializer line.
		std::string AttributeItems(const std::vector<Attribute>& attributeExpression)
		{
			std::string items;

			for (const Attribute& attribute : attributeExpression)
			{
				items += "{ " + Quote(attribute.m_Key) + ", " + Quote(AttributeValue(attribute.m_Value)) + " }, ";
			}

			return items;
		}

		// `//[[meta::property[.Serialize = true]]]` comment tags: each becomes a compile-time check that the designators are
		// fields of the real struct meta::Property (or Struct / Enum) and that the values have the right types. Assignments
		// instead of a designated initializer, so the order the user wrote them in does not matter.
		void EmitTagChecks(Writer& writer, const std::string& owner, const std::vector<TagCheck>& checks)
		{
			for (const TagCheck& check : checks)
			{
				writer << "// tag check: " << owner << " -> meta::" << check.m_Type << "\n";
				writer << "static_assert\n";
				writer << "(\n";
				writer << "    []\n";
				writer << "    {\n";
				writer << "        meta::" << check.m_Type << " tag{};\n";

				for (const Attribute& designator : check.m_Designators)
				{
					writer << "        tag." << designator.m_Key << " = " << designator.m_Value << ";\n";
				}

				writer << "        static_cast<void>(tag);\n";
				writer << "        return true;\n";
				writer << "    }()\n";
				writer << ");\n";
			}
		}

		// An Hlsl struct: the C++ layout must be the constant buffer layout metagen computed for the generated HlslSource text.
		void EmitHLSLLayoutChecks(Writer& writer, const TypeDeclaration& type)
		{
			if (type.m_HlslSize == 0)
			{
				return;
			}

			const std::string name = "::" + type.QualifiedName();

			for (const FieldDeclaration& field : type.m_Fields)
			{
				writer << "static_assert(offsetof(" << name << ", " << field.m_Name
					   << ") == " << static_cast<uint64_t>(field.m_HlslOffset) << ", "
					   << Quote
					   (
						   type.QualifiedName() + "::" + field.m_Name +
						   ": the C++ offset differs from the HLSL constant buffer layout (add padding members)"
					   )
					   << ");\n";
			}

			writer << "static_assert(sizeof(" << name << ") == " << static_cast<uint64_t>(type.m_HlslSize) << ", "
				   << Quote
				   (
					   type.QualifiedName() +
					   ": the C++ size differs from the HLSL constant buffer size (add padding members)"
				   )
				   << ");\n";
		}

		// Table variant: `const reflect::Attribute NAME[] = { ... };`, returns "NAME, count" or "nullptr, 0".
		std::string EmitAttributeArray(Writer& writer, const std::string& name, const std::vector<Attribute>& attributes)
		{
			if (attributes.empty())
			{
				return "nullptr, 0";
			}

			writer << "const reflect::Attribute " << name << "[] = { " << AttributeItems(attributes) << "};\n";

			return name + ", " + std::to_string(attributes.size());
		}

		// One row of FIELDS_<id>:
		// `{ "name", hash, "type", 0, offsetof(T, name), element size, count, container, flags, vector ops, attributes, nullptr },`
		void EmitTableField
		(
			Writer& writer,
			const std::string& qualifiedTypeName,
			const FieldDeclaration& field,
			const std::string& attributes
		)
		{
			const std::string member = qualifiedTypeName + "::" + field.m_Name;
			const std::string offset = "offsetof(" + qualifiedTypeName + ", " + field.m_Name + ")";
			std::string elementSize = "sizeof(" + member + ")";
			std::string count = "1";
			std::string vectorOps = "nullptr";

			if (field.m_ContainerType == ContainerType::ARRAY)
			{
				elementSize = "sizeof(" + member + "[0])";
				count = "sizeof(" + member + ") / sizeof(" + member + "[0])";
			}
			else if (field.m_ContainerType == ContainerType::VECTOR)
			{
				elementSize = "sizeof(decltype(" + member + ")::value_type)";
				vectorOps = "reflect::VectorOperationsFor<decltype(" + member + ")>()";
			}

			writer << "    { " << Quote(field.m_Name) << ", " << Hex64(Fnv1a64(field.m_Name)) << ", " << Quote(field.m_Type)
				   << ", 0, " << offset << ", " << elementSize << ", " << count << ", " << ContainerName(field.m_ContainerType)
				   << ", " << static_cast<uint64_t>(FieldFlagsOf(field)) << ", " << vectorOps << ", " << attributes
				   << ", nullptr },\n";
		}

		void EmitTableStruct(Writer& writer, const TypeDeclaration& type, const std::string& id, const std::string& source)
		{
			const std::string qualified = "::" + type.QualifiedName();
			const std::string typeAttributes = EmitAttributeArray(writer, "ATTRIBUTES_" + id, type.m_Attributes);

			std::vector<std::string> fieldAttributes;

			for (const FieldDeclaration& field : type.m_Fields)
			{
				const std::string name = "ATTRIBUTES_" + id + "_" + field.m_Name;
				fieldAttributes.push_back(EmitAttributeArray(writer, name, field.m_Attributes));
			}

			if (!type.m_Fields.empty())
			{
				writer << "// name, name hash, element type, type id (0: by name), offset, element size, count, container, "
						  "flags,\n";
				writer << "// vector ops, attributes, attribute count, resolved type\n";
				writer << "reflect::FieldInfo FIELDS_" << id << "[] = {\n";

				for (size_t i = 0; i < type.m_Fields.size(); ++i)
				{
					EmitTableField(writer, qualified, type.m_Fields[i], fieldAttributes[i]);
				}

				writer << "};\n";
			}

			const std::string fields =
				type.m_Fields.empty()
					? "nullptr, 0"
					: "FIELDS_" + id + ", " + std::to_string(type.m_Fields.size());

			writer << "reflect::TypeInfo TYPE_" << id << " = {\n";
			writer << "    " << Quote(type.QualifiedName()) << ", " << Quote(type.m_Namespace) << ", "
				   << Hex64(Fnv1a64(type.QualifiedName())) << ", reflect::TypeCode::STRUCT,\n";
			writer << "    sizeof(" << qualified << "), alignof(" << qualified << "), " << fields << ", nullptr, 0, false, "
				   << typeAttributes << ",\n";
			writer << "    " << Quote(source) << ",\n";
			writer << "};\n";
			writer << "\n";
		}

		void EmitTableEnum(Writer& writer, const TypeDeclaration& type, const std::string& id, const std::string& source)
		{
			const std::string qualified = "::" + type.QualifiedName();
			const std::string typeAttributes = EmitAttributeArray(writer, "ATTRIBUTES_" + id, type.m_Attributes);

			if (!type.m_Enumerators.empty())
			{
				writer << "const reflect::EnumValue VALUES_" << id << "[] = {\n";

				for (const EnumeratorDeclaration& value : type.m_Enumerators)
				{
					writer << "    { " << Quote(value.m_Name) << ", static_cast<i64>(" << qualified << "::" << value.m_Name
						   << ") },\n";
				}

				writer << "};\n";
			}

			const std::string values =
				type.m_Enumerators.empty()
					? "nullptr, 0"
					: "VALUES_" + id + ", " + std::to_string(type.m_Enumerators.size());

			const std::string isSigned = "std::is_signed_v<std::underlying_type_t<" + qualified + ">>";
			writer << "reflect::TypeInfo TYPE_" << id << " = {\n";
			writer << "    " << Quote(type.QualifiedName()) << ", " << Quote(type.m_Namespace) << ", "
				   << Hex64(Fnv1a64(type.QualifiedName())) << ", reflect::TypeCode::ENUM,\n";
			writer << "    sizeof(" << qualified << "), alignof(" << qualified << "), nullptr, 0, " << values << ", "
				   << isSigned << ", " << typeAttributes << ",\n";
			writer << "    " << Quote(source) << ",\n";
			writer << "};\n";
			writer << "\n";
		}

		// Emits the arrays of a value list bottom-up; returns "NAME, count" or "nullptr, 0". Child arrays are named
		// <prefix>VALUES_<counter>; the prefix carries the file stem, so the files of one target can share a batch
		// translation unit (metagen_target BATCH_SIZE).
		std::string EmitValues
		(
			Writer& writer,
			const std::vector<TableValue>& values,
			const std::string& name,
			const std::string& prefix,
			int& counter
		)
		{
			if (values.empty())
			{
				return "nullptr, 0";
			}

			std::vector<std::string> children;

			for (const TableValue& value : values)
			{
				const std::string child = prefix + "VALUES_" + std::to_string(counter++);
				children.push_back(EmitValues(writer, value.m_Items, child, prefix, counter));
			}

			writer << "const reflect::MetaValue " << name << "[] = {\n";

			for (size_t i = 0; i < values.size(); ++i)
			{
				const TableValue& value = values[i];
				const char* kind = value.m_Type == MetaValueType::STRING ? "STRING"
					: value.m_Type == MetaValueType::LIST                ? "LIST"
					: value.m_Type == MetaValueType::OBJECT              ? "OBJECT"
					: "WORD";
				// STRING text keeps its escapes as written in the .meta file: emit it between quotes unchanged.
				const std::string text =
					value.m_Type == MetaValueType::STRING ? "\"" + value.m_Text + "\"" : Quote(value.m_Text);

				std::string defaultText = value.m_Default;

				const bool isLongEnough = defaultText.size() >= 2;
				const char firstCharacter = isLongEnough ? defaultText.front() : '\0';
				const bool isQuoted = firstCharacter == '"';

				if (!isQuoted)
				{
					defaultText = Quote(defaultText);
				}

				writer << "    { reflect::MetaValueType::" << kind << ", " << Quote(value.m_Key) << ", " << text << ", "
					   << defaultText << ", " << children[i] << " },\n";
			}

			writer << "};\n";

			return name + ", " + std::to_string(values.size());
		}
	} // namespace

	std::string MakeIdentifier(std::string_view text)
	{
		std::string out;
		out.reserve(text.size());

		for (char character : text)
		{
			const bool ok = (character >= 'a' && character <= 'z') ||
				(character >= 'A' && character <= 'Z') ||
				(character >= '0' && character <= '9') ||
				character == '_';
			out.push_back(ok ? character : '_');
		}

		const bool isEmpty = out.empty();
		const char firstCharacter = isEmpty ? '\0' : out[0];
		const bool isDigitFirst = firstCharacter >= '0' && firstCharacter <= '9';

		if (isEmpty || isDigitFirst)
		{
			out.insert(out.begin(), '_');
		}

		return out;
	}

	namespace
	{
		// What the generated includes depend on: any vector field, any tag check.
		struct IncludeNeeds
		{
			bool m_AnyVector = false;
			bool m_AnyTagCheck = false;
		};

		IncludeNeeds FindIncludeNeeds(const FileModel& model)
		{
			IncludeNeeds needs;

			for (const TypeDeclaration& type : model.m_Types)
			{
				needs.m_AnyTagCheck |= !type.m_TagChecks.empty();

				for (const FieldDeclaration& field : type.m_Fields)
				{
					needs.m_AnyVector |= field.m_ContainerType == ContainerType::VECTOR;
					needs.m_AnyTagCheck |= !field.m_TagChecks.empty();
				}
			}

			return needs;
		}

		// The records that have no @schema: they stay generic string trees.
		std::vector<const RecordDeclaration*> CollectUntypedRecords(const FileModel& model)
		{
			std::vector<const RecordDeclaration*> untypedRecords;

			for (const RecordDeclaration& record : model.m_Records)
			{
				if (!IsTypedRecord(model, record))
				{
					untypedRecords.push_back(&record);
				}
			}

			return untypedRecords;
		}

		// The banner, the includes and the opening of the warning-suppression block.
		void EmitFileHeader
		(
			Writer& writer,
			const FileModel& model,
			const EmitOptions& options,
			const TypedRecordEmit& typed,
			const IncludeNeeds& needs
		)
		{
			writer << "// " << options.m_Stem << ".meta.cpp - generated by " << TOOL_VERSION << " (variant: table) from "
				   << options.m_SourcePath << ". Do not edit.\n";

			if (!model.m_Types.empty())
			{
				writer << "#include " << Quote(options.m_IncludePath) << "\n";
				writer << "\n";
			}

			writer << "#include <Reflect/Registry.h>\n";
			writer << typed.m_Includes;

			if (!model.m_Types.empty())
			{
				if (needs.m_AnyVector)
				{
					writer << "#include <Reflect/VectorOperations.h>\n";
				}

				if (needs.m_AnyTagCheck)
				{
					writer << "#include <Reflect/MetaTags.h>\n";
				}

				writer << "\n";
				writer << "#include <cstddef>\n";
				writer << "#include <type_traits>\n";
				writer << "\n";
				// offsetof on a type that is not standard-layout is "conditionally supported".
				// A std::string member can make a type so.
				//
				// Why it is safe:
				//   - Every compiler we build with supports it for types without virtual base classes.
				//   - Tagged structs have no base classes at all (the parser rejects them), so the layout is fixed.
				//
				// The warning:
				//   - Only the generated tables silence it, between push and pop. User code keeps it.
				//   - clang targeting MSVC does not define __GNUC__, hence the separate clang branch.
				writer << "#if defined(__clang__)\n";
				writer << "#pragma clang diagnostic push\n";
				writer << "#pragma clang diagnostic ignored \"-Winvalid-offsetof\"\n";
				writer << "#elif defined(__GNUC__)\n";
				writer << "#pragma GCC diagnostic push\n";
				writer << "#pragma GCC diagnostic ignored \"-Winvalid-offsetof\"\n";
				writer << "#endif\n";
			}

			writer << "\n";
		}

		// The tag checks, layout checks and table of every tagged type; returns the type ids in declaration order.
		std::vector<std::string> EmitTypeTables(Writer& writer, const FileModel& model, const EmitOptions& options)
		{
			std::vector<std::string> ids;

			for (const TypeDeclaration& type : model.m_Types)
			{
				const std::string id = MakeIdentifier(type.QualifiedName());
				// No line numbers here: an edit above the type must not rewrite this file (no recompile, no relink).
				writer << "// ---- " << type.QualifiedName() << "\n";
				EmitTagChecks(writer, type.QualifiedName(), type.m_TagChecks);
				EmitHLSLLayoutChecks(writer, type);

				for (const FieldDeclaration& field : type.m_Fields)
				{
					EmitTagChecks(writer, type.QualifiedName() + "::" + field.m_Name, field.m_TagChecks);
				}

				ids.push_back(id);

				if (type.m_RecordType == DeclarationType::STRUCT)
				{
					EmitTableStruct(writer, type, id, options.m_SourcePath);
				}
				else
				{
					EmitTableEnum(writer, type, id, options.m_SourcePath);
				}
			}

			return ids;
		}

		// The generic (untyped) record entries and the RECORDS_<stem> table that lists them.
		void EmitUntypedRecordTable
		(
			Writer& writer,
			const std::vector<const RecordDeclaration*>& untypedRecords,
			const EmitOptions& options
		)
		{
			// Names carry the file stem (RECORDS_nodes, nodes_ENTRIES_0), unique within a target.
			const std::string prefix = options.m_Stem + "_";
			int counter = 0;
			std::vector<std::string> entries;
			entries.reserve(untypedRecords.size());

			for (const RecordDeclaration* record : untypedRecords)
			{
				const std::string name = prefix + "ENTRIES_" + std::to_string(counter++);
				entries.push_back(EmitValues(writer, record->m_Entries, name, prefix, counter));
			}

			writer << "const reflect::Record RECORDS_" << options.m_Stem << "[] = {\n";

			for (size_t i = 0; i < untypedRecords.size(); ++i)
			{
				const RecordDeclaration& record = *untypedRecords[i];
				writer << "    { " << Quote(record.m_Type) << ", " << Quote(record.m_Name) << ", " << entries[i] << ", "
					   << Quote(options.m_SourcePath) << ", " << static_cast<uint64_t>(record.m_Line) << " },\n";
			}

			writer << "};\n";
		}

		// The anonymous namespace with every table of the file; returns the type ids to register.
		std::vector<std::string> EmitTables
		(
			Writer& writer,
			const FileModel& model,
			const EmitOptions& options,
			const TypedRecordEmit& typed,
			const std::vector<const RecordDeclaration*>& untypedRecords
		)
		{
			std::vector<std::string> ids;

			const bool hasNoTypes = model.m_Types.empty();
			const bool hasNoRecords = model.m_Records.empty();

			if (hasNoTypes && hasNoRecords)
			{
				return ids;
			}

			writer << "namespace\n";
			writer << "{\n";
			ids = EmitTypeTables(writer, model, options);
			writer << typed.m_Tables;

			if (!untypedRecords.empty())
			{
				EmitUntypedRecordTable(writer, untypedRecords, options);
			}

			writer << "} // namespace\n";
			writer << "\n";

			return ids;
		}

		// The function the registry file calls for this input. A file without tagged declarations still gets it; its parameter
		// is unnamed, so the empty body needs no unused-variable marker.
		void EmitRegisterFunction
		(
			Writer& writer,
			const EmitOptions& options,
			const TypedRecordEmit& typed,
			const std::vector<std::string>& ids,
			const std::vector<const RecordDeclaration*>& untypedRecords
		)
		{
			const std::string target = MakeIdentifier(options.m_Target);
			const bool hasNoIds = ids.empty();
			const bool hasNoUntypedRecords = untypedRecords.empty();
			const bool hasNoRegistrations = typed.m_Registrations.empty();
			const bool empty = hasNoIds && hasNoUntypedRecords && hasNoRegistrations;

			const char* parameter =
				empty
					? "reflect::Registry& /*registry: no tagged declarations in this file*/"
					: "reflect::Registry& registry";
			writer << "void MetaRegisterFile_" << target << "_" << options.m_Stem << "(" << parameter << ")\n";
			writer << "{\n";

			for (const std::string& id : ids)
			{
				writer << "    reflect::AddType(registry, &TYPE_" << id << ");\n";
			}

			if (!untypedRecords.empty())
			{
				writer << "    reflect::AddRecords(registry, RECORDS_" << options.m_Stem << ", "
					   << static_cast<uint64_t>(untypedRecords.size()) << ");\n";
			}

			for (const TypedTableRegistration& registration : typed.m_Registrations)
			{
				writer << "    reflect::AddTypedRecords(registry, " << Quote(registration.m_Kind) << ", "
					   << registration.m_Table << ", " << static_cast<uint64_t>(registration.m_Count) << ", sizeof("
					   << registration.m_RowType << "));\n";
			}

			writer << "}\n";
		}
	} // namespace

	std::string EmitFile(const FileModel& model, const EmitOptions& options)
	{
		Writer writer;
		// Records with a @schema become typed rows (TypedRecords.cpp); the others stay generic string trees.
		const TypedRecordEmit typed = EmitTypedRecords(model, options.m_Stem, options.m_SourcePath);
		const std::vector<const RecordDeclaration*> untypedRecords = CollectUntypedRecords(model);
		EmitFileHeader(writer, model, options, typed, FindIncludeNeeds(model));
		const std::vector<std::string> ids = EmitTables(writer, model, options, typed, untypedRecords);

		if (!model.m_Types.empty())
		{
			writer << "#if defined(__clang__)\n";
			writer << "#pragma clang diagnostic pop\n";
			writer << "#elif defined(__GNUC__)\n";
			writer << "#pragma GCC diagnostic pop\n";
			writer << "#endif\n";
			writer << "\n";
		}

		EmitRegisterFunction(writer, options, typed, ids, untypedRecords);

		return std::move(writer.m_Out);
	}

	std::string EmitRegistry(std::string_view target, const std::vector<std::string>& stems)
	{
		const std::string id = MakeIdentifier(target);
		Writer writer;
		writer << "// " << id << ".registry.meta.cpp - generated by " << TOOL_VERSION << ". Do not edit.\n";
		writer << "// Rewritten only when files are added to or removed from the target.\n";
		writer << "#include <Reflect/Registry.h>\n";
		writer << "\n";

		for (const std::string& stem : stems)
		{
			writer << "void MetaRegisterFile_" << id << "_" << stem << "(reflect::Registry& registry);\n";
		}

		writer << "\n";
		writer << "void MetaRegister_" << id << "(reflect::Registry& registry);\n";
		const char* parameter = stems.empty() ? "reflect::Registry& /*registry*/" : "reflect::Registry& registry";
		writer << "void MetaRegister_" << id << "(" << parameter << ")\n";
		writer << "{\n";

		for (const std::string& stem : stems)
		{
			writer << "    MetaRegisterFile_" << id << "_" << stem << "(registry);\n";
		}

		writer << "}\n";

		return std::move(writer.m_Out);
	}

	std::string EmitHLSLHeader(std::string_view target, const std::vector<HLSLStruct>& structs)
	{
		Writer writer;
		writer << "// " << MakeIdentifier(target) << " GPU structs - generated by " << TOOL_VERSION << ". Do not edit.\n";
		writer
			<< "// One struct per //[[meta::struct[.Hlsl = true]]] C++ struct; the C++ side static_asserts the same offsets and size.\n";
		writer << "#ifndef PRISMLAB_GENERATED_GPU_STRUCTS\n";
		writer << "#define PRISMLAB_GENERATED_GPU_STRUCTS\n";

		for (const HLSLStruct& item : structs)
		{
			writer << "\n// C++: " << item.m_QualifiedName << "\n";
			writer << item.m_Source;
		}

		writer << "\n#endif\n";

		return std::move(writer.m_Out);
	}
} // namespace metagen
