// Tools/Metagen/Src/TypedRecords.cpp
// Typed record tables: a `@schema <kind> { ... }` record in a .meta file describes the C++ rows of that file's records.
//
// How it works:
//   - Every `@<kind> Name { ... }` record of the same file becomes one row of a C++ struct (designated initializers).
//   - So no program parses the records as strings at start-up.
//
// Schema example:
//   @schema node {
//       header: "Material/NodeRecord.h",            // included by the generated file
//       row: material::NodeRecord,                  // the row struct; needs m_Name, m_SourceFile, m_Line
//       category: [string, m_Category],             // key: [field type, member, ...type parameters]
//       op: [op, m_Op, material::OpRecord, material::Op],
//       inputs: [sockets, m_Inputs, material::SocketRecord, material::SocketType, material::Attribute],
//   }
//
// Field types (value in the record -> initializer):
//   string   word or "text"                      -> "text"
//   enum     word; parameter: enum Q             -> Q::UPPERCASE_WORD      (the C++ compiler rejects an unknown name)
//   op       word or word.N; parameters: row type, enum Q -> RowType{ Q::UPPERCASE_WORD, N }
//   ops      [word, word.N, ...]                 -> span of op rows
//   sockets  [name: type = default, ...]         -> span of RowType{ .m_Name, .m_Type = TypeQ::UPPER, .m_DefaultValue | .m_DefaultAttribute }
//            (parameters: row type, type enum, attribute enum; a default is a number or `attr.<name>`)
//   names    [name: word, ...]                   -> span of RowType{ .m_Name, .m_Text }   (parameter: row type)
//
// Members and errors:
//   - The members appear in the row struct in the schema's order (designated initializers must).
//   - A key that is not in the schema is a metagen error at the record's line.
//   - So is a key written twice, or a value of the wrong shape.
#include <algorithm>
#include <cstdlib>

#include "Metagen.h"

namespace metagen
{
	namespace
	{
		struct SchemaField
		{
			std::string m_Key;
			std::string m_FieldType;
			std::string m_Member;
			std::vector<std::string> m_Parameters;
		};

		struct Schema
		{
			std::string m_Kind;
			std::string m_Header;
			std::string m_Row;
			std::vector<SchemaField> m_Fields;
		};

		constexpr const char* SCHEMA_TYPE = "schema";
		constexpr size_t UNKNOWN_FIELD_TYPE = static_cast<size_t>(-1);

		// How many parameters follow the member name for a field type.
		size_t ParameterCount(const std::string& fieldType)
		{
			if (fieldType == "string")
			{
				return 0;
			}

			if (fieldType == "enum" || fieldType == "names")
			{
				return 1;
			}

			if (fieldType == "op" || fieldType == "ops")
			{
				return 2;
			}

			if (fieldType == "sockets")
			{
				return 3;
			}

			return UNKNOWN_FIELD_TYPE;
		}

		void AddError(FileModel& model, uint32_t line, std::string message)
		{
			Diagnostic d;
			d.m_Line = line;
			d.m_Message = std::move(message);
			model.m_Diagnostics.push_back(std::move(d));
		}

		// Reads one schema record; false (with a diagnostic) when it is malformed.
		bool ReadSchema(FileModel& model, const RecordDeclaration& record, Schema& schema)
		{
			schema.m_Kind = record.m_Name;

			for (const TableValue& entry : record.m_Entries)
			{
				const bool isList = entry.m_Type == MetaValueType::LIST;
				const bool hasTypeAndMember = entry.m_Items.size() >= 2;

				if (entry.m_Key == "header" && entry.m_Type == MetaValueType::STRING)
				{
					schema.m_Header = entry.m_Text;
				}
				else if (entry.m_Key == "row" && entry.m_Type == MetaValueType::WORD)
				{
					schema.m_Row = entry.m_Text;
				}
				else if (isList && hasTypeAndMember)
				{
					SchemaField field;
					field.m_Key = entry.m_Key;
					field.m_FieldType = entry.m_Items[0].m_Text;
					field.m_Member = entry.m_Items[1].m_Text;

					for (size_t i = 2; i < entry.m_Items.size(); ++i)
					{
						field.m_Parameters.push_back(entry.m_Items[i].m_Text);
					}

					if (field.m_Parameters.size() != ParameterCount(field.m_FieldType))
					{
						AddError
						(
							model,
							record.m_Line,
							"@schema " + record.m_Name + ": field '" + entry.m_Key + "' of type '" + field.m_FieldType +
								"' is unknown or has the wrong number of parameters (see TypedRecords.cpp)"
						);

						return false;
					}

					schema.m_Fields.push_back(std::move(field));
				}
				else
				{
					AddError
					(
						model,
						record.m_Line,
						"@schema " + record.m_Name + ": '" + entry.m_Key +
							"' is neither header, row nor `key: [type, member, ...]`"
					);

					return false;
				}
			}

			if (schema.m_Row.empty())
			{
				AddError(model, record.m_Line, "@schema " + record.m_Name + " needs `row: <struct>`");

				return false;
			}

			return true;
		}

		std::vector<Schema> ReadSchemas(FileModel& model)
		{
			std::vector<Schema> schemas;

			for (const RecordDeclaration& record : model.m_Records)
			{
				if (record.m_Type == SCHEMA_TYPE)
				{
					Schema schema;

					if (ReadSchema(model, record, schema))
					{
						schemas.push_back(std::move(schema));
					}
				}
			}

			return schemas;
		}

		const Schema* FindSchemaFor(const std::vector<Schema>& schemas, const std::string& kind)
		{
			for (const Schema& schema : schemas)
			{
				if (schema.m_Kind == kind)
				{
					return &schema;
				}
			}

			return nullptr;
		}

		const SchemaField* FindField(const Schema& schema, const std::string& key)
		{
			for (const SchemaField& field : schema.m_Fields)
			{
				if (field.m_Key == key)
				{
					return &field;
				}
			}

			return nullptr;
		}

		bool IsDigit(char c)
		{
			return c >= '0' && c <= '9';
		}

		size_t SkipDigits(const std::string& text, size_t index)
		{
			while (index < text.size())
			{
				if (!IsDigit(text[index]))
				{
					break;
				}

				++index;
			}

			return index;
		}

		// A decimal number as NumberLiteral can turn into a float literal: [+-] digits [. digits] [e [+-] digits].
		// Hex (0x1E), nan and inf are not accepted.
		bool IsNumber(const std::string& text)
		{
			const size_t length = text.size();
			size_t index = 0;
			size_t digitCount = 0;

			if (index < length && (text[index] == '+' || text[index] == '-'))
			{
				++index;
			}

			for (; index < text.size() && IsDigit(text[index]); ++index)
			{
				++digitCount;
			}

			if (index < length && text[index] == '.')
			{
				for (++index; index < text.size() && IsDigit(text[index]); ++index)
				{
					++digitCount;
				}
			}

			if (digitCount == 0)
			{
				return false;
			}

			if (index < length && (text[index] == 'e' || text[index] == 'E'))
			{
				++index;

				if (index < length && (text[index] == '+' || text[index] == '-'))
				{
					++index;
				}

				const size_t exponentStart = index;

				index = SkipDigits(text, index);

				if (index == exponentStart)
				{
					return false;
				}
			}

			return index == length;
		}

		bool IsIdentifier(const std::string& text)
		{
			const bool isEmpty = text.empty();
			const char firstCharacter = isEmpty ? '\0' : text[0];
			const bool isDigitFirst = firstCharacter >= '0' && firstCharacter <= '9';

			if (isEmpty || isDigitFirst)
			{
				return false;
			}

			for (char c : text)
			{
				const bool isPart = c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');

				if (!isPart)
				{
					return false;
				}
			}

			return true;
		}

		// "attr.<name>": a default that names an attribute of the node.
		bool IsAttributeReference(const std::string& text)
		{
			const bool hasPrefix = text.rfind("attr.", 0) == 0;

			if (!hasPrefix)
			{
				return false;
			}

			return IsIdentifier(text.substr(5));
		}

		std::string Upper(std::string text)
		{
			for (char& c : text)
			{
				if (c >= 'a' && c <= 'z')
				{
					c = static_cast<char>(c - 'a' + 'A');
				}
			}

			return text;
		}

		// "word" or "word.N" of an op value: the name and the immediate; false when it is neither.
		bool SplitOpWord(const TableValue& value, std::string& name, std::string& immediate)
		{
			if (value.m_Type != MetaValueType::WORD)
			{
				return false;
			}

			const size_t dot = value.m_Text.find('.');
			name = value.m_Text.substr(0, dot);
			immediate = dot == std::string::npos ? "0" : value.m_Text.substr(dot + 1);

			const bool isNameValid = IsIdentifier(name);

			const bool isImmediateEmpty = immediate.empty();

			if (!isNameValid || isImmediateEmpty)
			{
				return false;
			}

			const size_t firstNonDigit = immediate.find_first_not_of("0123456789");

			return firstNonDigit == std::string::npos;
		}

		// Why `value` does not fit `field`, or "".
		std::string CheckValue(const SchemaField& field, const TableValue& value)
		{
			const std::string& type = field.m_FieldType;
			std::string name;
			std::string immediate;

			if (type == "string")
			{
				return value.m_Type == MetaValueType::WORD || value.m_Type == MetaValueType::STRING
					? ""
					: "needs a word or a string";
			}

			if (type == "enum")
			{
				if (value.m_Type != MetaValueType::WORD)
				{
					return "needs one name";
				}

				const bool isNameValid = IsIdentifier(value.m_Text);

				return isNameValid ? "" : "needs one name";
			}

			if (type == "op")
			{
				return SplitOpWord(value, name, immediate) ? "" : "needs `name` or `name.N`";
			}

			if (value.m_Type != MetaValueType::LIST)
			{
				return "needs a [list]";
			}

			for (const TableValue& item : value.m_Items)
			{
				if (type == "ops")
				{
					const bool isOpWord = SplitOpWord(item, name, immediate);

					if (!isOpWord)
					{
						return "items need `name` or `name.N`";
					}
				}

				const bool hasNoKey = item.m_Key.empty();
				const bool isNestedValue = item.m_Type == MetaValueType::LIST || item.m_Type == MetaValueType::OBJECT;

				if (type == "names" && (hasNoKey || isNestedValue))
				{
					return "items need `name: word`";
				}

				if (type == "sockets")
				{
					const bool isNameValid = IsIdentifier(item.m_Text);

					if (hasNoKey || item.m_Type != MetaValueType::WORD || !isNameValid)
					{
						return "items need `name: type`";
					}

					const std::string& defaultText = item.m_Default;
					const bool isAttribute = IsAttributeReference(defaultText);
					const bool hasDefault = !defaultText.empty();
					const bool isNumber = IsNumber(defaultText);

					if (hasDefault && !isAttribute && !isNumber)
					{
						return "bad default '" + defaultText + "' (a number or attr.<name>)";
					}
				}
			}

			return "";
		}

		std::string NumberLiteral(const std::string& text)
		{
			return text.find_first_of(".eE") == std::string::npos ? text + ".0f" : text + "f";
		}

		std::string QuoteText(const TableValue& value)
		{
			if (value.m_Type == MetaValueType::STRING)
			{
				return "\"" + value.m_Text + "\""; // escapes kept as written, like EmitValues
			}

			std::string out = "\"";

			for (char c : value.m_Text)
			{
				if (c == '"' || c == '\\')
				{
					out += '\\';
				}

				out += c;
			}

			return out + "\"";
		}

		std::string QuoteWord(const std::string& text)
		{
			TableValue value;
			value.m_Text = text;

			return QuoteText(value);
		}

		std::string OpInitializer(const SchemaField& field, const TableValue& value)
		{
			std::string name;
			std::string immediate;
			SplitOpWord(value, name, immediate);

			return "{ " + field.m_Parameters[1] + "::" + Upper(name) + ", " + immediate + " }";
		}

		struct ListWriter
		{
			std::string& m_Text;
			const std::string& m_Prefix;
			int& m_Counter;
		};

		// Emits the array of a list field; returns "{ NAME, count }" or "{}".
		std::string EmitList(ListWriter& out, const SchemaField& field, const TableValue& value)
		{
			if (value.m_Items.empty())
			{
				return "{}";
			}

			const std::string name = out.m_Prefix + "LIST_" + std::to_string(out.m_Counter++);
			const std::string& rowType = field.m_Parameters[0];
			out.m_Text += "const " + rowType + " " + name + "[] = {\n";

			for (const TableValue& item : value.m_Items)
			{
				if (field.m_FieldType == "ops")
				{
					out.m_Text += "    " + OpInitializer(field, item) + ",\n";
				}
				else if (field.m_FieldType == "names")
				{
					out.m_Text += "    { .m_Name = " + QuoteWord(item.m_Key) + ", .m_Text = " + QuoteText(item) + " },\n";
				}
				else
				{
					std::string row = "    { .m_Name = " + QuoteWord(item.m_Key) + ", .m_Type = " + field.m_Parameters[1] +
						"::" + Upper(item.m_Text);

					if (item.m_Default.rfind("attr.", 0) == 0)
					{
						row += ", .m_DefaultAttribute = " + field.m_Parameters[2] + "::" + Upper(item.m_Default.substr(5));
					}
					else if (!item.m_Default.empty())
					{
						row += ", .m_DefaultValue = " + NumberLiteral(item.m_Default);
					}

					out.m_Text += row + " },\n";
				}
			}

			out.m_Text += "};\n";

			return "{ " + name + ", " + std::to_string(value.m_Items.size()) + " }";
		}
	} // namespace

	namespace
	{
		// Describes what is wrong with one record entry against its schema; empty when the entry is fine.
		std::string FindEntryProblem(const Schema& schema, const TableValue& entry, const std::vector<std::string>& seen)
		{
			const SchemaField* field = FindField(schema, entry.m_Key);

			if (!field)
			{
				return "key '" + entry.m_Key + "' is not in the schema of @" + schema.m_Kind;
			}

			if (std::find(seen.begin(), seen.end(), entry.m_Key) != seen.end())
			{
				return "key '" + entry.m_Key + "' is written twice";
			}

			const std::string why = CheckValue(*field, entry);

			return why.empty() ? std::string() : "'" + entry.m_Key + "' " + why;
		}

		// Reports every schema violation of one record as a diagnostic.
		void ValidateRecord(FileModel& model, const RecordDeclaration& record, const Schema& schema)
		{
			std::vector<std::string> seen;
			seen.reserve(record.m_Entries.size());

			for (const TableValue& entry : record.m_Entries)
			{
				const std::string problem = FindEntryProblem(schema, entry, seen);
				seen.push_back(entry.m_Key);

				if (problem.empty())
				{
					continue;
				}

				AddError(model, record.m_Line, "@" + record.m_Type + " " + record.m_Name + ": " + problem);
			}
		}
	} // namespace

	void ValidateRecordSchemas(FileModel& model)
	{
		const std::vector<Schema> schemas = ReadSchemas(model);

		for (const RecordDeclaration& record : model.m_Records)
		{
			const Schema* schema = record.m_Type == SCHEMA_TYPE ? nullptr : FindSchemaFor(schemas, record.m_Type);

			if (schema)
			{
				ValidateRecord(model, record, *schema);
			}
		}
	}

	bool IsTypedRecord(const FileModel& model, const RecordDeclaration& record)
	{
		if (record.m_Type == SCHEMA_TYPE)
		{
			return true; // a schema is never a runtime record
		}

		for (const RecordDeclaration& other : model.m_Records)
		{
			if (other.m_Type == SCHEMA_TYPE && other.m_Name == record.m_Type)
			{
				return true;
			}
		}

		return false;
	}

	namespace
	{
		// Appends the initializer of one record entry for its schema field, as ", .member = value".
		void AppendFieldInitializer(std::string& row, ListWriter& lists, const SchemaField& field, const TableValue& entry)
		{
			row += ", ." + field.m_Member + " = ";

			if (field.m_FieldType == "string")
			{
				row += QuoteText(entry);
			}
			else if (field.m_FieldType == "enum")
			{
				row += field.m_Parameters[0] + "::" + Upper(entry.m_Text);
			}
			else if (field.m_FieldType == "op")
			{
				row += OpInitializer(field, entry);
			}
			else
			{
				row += EmitList(lists, field, entry);
			}
		}

		// Builds the row initializer of one record (without the closing brace); list arrays go to `lists`.
		std::string EmitRecordRow
		(
			ListWriter& lists,
			const Schema& schema,
			const RecordDeclaration& record,
			const std::string& sourcePath
		)
		{
			std::string row = "    { .m_Name = " + QuoteWord(record.m_Name) + ", .m_SourceFile = " + QuoteWord(sourcePath) +
				", .m_Line = " + std::to_string(record.m_Line);

			for (const SchemaField& field : schema.m_Fields)
			{
				for (const TableValue& entry : record.m_Entries)
				{
					if (entry.m_Key == field.m_Key)
					{
						AppendFieldInitializer(row, lists, field, entry);
					}
				}
			}

			return row;
		}

		// Emits the row array of one schema into result.m_Tables and registers it.
		void EmitSchemaTable
		(
			TypedRecordEmit& result,
			const FileModel& model,
			const Schema& schema,
			const std::string& stem,
			const std::string& sourcePath,
			int& counter
		)
		{
			if (!schema.m_Header.empty())
			{
				result.m_Includes += "#include " + QuoteWord(schema.m_Header) + "\n";
			}

			const std::string prefix = stem + "_" + schema.m_Kind + "_";
			std::string rows;
			uint32_t rowCount = 0;

			for (const RecordDeclaration& record : model.m_Records)
			{
				if (record.m_Type != schema.m_Kind)
				{
					continue;
				}

				ListWriter lists
				{
					.m_Text = result.m_Tables,
					.m_Prefix = prefix,
					.m_Counter = counter,
				};

				rows += EmitRecordRow(lists, schema, record, sourcePath) + " },\n";
				++rowCount;
			}

			const std::string table = "TYPED_" + prefix + "ROWS";
			// Rows name only the members a record sets: the omitted ones keep the struct's defaults on purpose.
			result.m_Tables += "#if defined(__clang__)\n#pragma clang diagnostic push\n"
							   "#pragma clang diagnostic ignored \"-Wmissing-field-initializers\"\n"
							   "#elif defined(__GNUC__)\n#pragma GCC diagnostic push\n"
							   "#pragma GCC diagnostic ignored \"-Wmissing-field-initializers\"\n#endif\n";
			result.m_Tables += "const " + schema.m_Row + " " + table + "[] = {\n" + rows + "};\n";
			result.m_Tables +=
				"#if defined(__clang__)\n#pragma clang diagnostic pop\n#elif defined(__GNUC__)\n#pragma GCC diagnostic pop\n#endif\n";
			result.m_Registrations.push_back
			(
				{
					.m_Kind = schema.m_Kind,
					.m_Table = table,
					.m_Count = rowCount,
					.m_RowType = schema.m_Row,
				}
			);
		}
	} // namespace

	TypedRecordEmit EmitTypedRecords(const FileModel& model, const std::string& stem, const std::string& sourcePath)
	{
		TypedRecordEmit result;
		// ReadSchemas reports to a model; the diagnostics were already raised by ValidateRecordSchemas.
		// Only the schema records are read, so only those are copied.
		FileModel scratch;

		for (const RecordDeclaration& record : model.m_Records)
		{
			if (record.m_Type == SCHEMA_TYPE)
			{
				scratch.m_Records.push_back(record);
			}
		}

		const std::vector<Schema> schemas = ReadSchemas(scratch);
		int counter = 0;

		for (const Schema& schema : schemas)
		{
			EmitSchemaTable(result, model, schema, stem, sourcePath, counter);
		}

		return result;
	}
} // namespace metagen
