// Source/Reflect/CommandLine.cpp
// Command-line parsing driven by the reflected type tables. See Reflect/CommandLine.h.

#include "Reflect/CommandLine.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "Core/Assert.h"

namespace
{

	char LowerAscii(char c)
	{
		return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
	}

	bool EqualsIgnoreCase(std::string_view a, std::string_view b)
	{
		if (a.size() != b.size())
		{
			return false;
		}

		for (size_t i = 0; i < a.size(); ++i)
		{
			if (LowerAscii(a[i]) != LowerAscii(b[i]))
			{
				return false;
			}
		}

		return true;
	}

	bool IsUpperAscii(char c)
	{
		return c >= 'A' && c <= 'Z';
	}

	std::vector<std::string_view> SplitPath(std::string_view text)
	{
		std::vector<std::string_view> parts;
		size_t begin = 0;
		const size_t textSize = text.size();

		for (size_t i = 0; i <= textSize; ++i)
		{
			if (i == textSize || text[i] == '.')
			{
				parts.push_back(text.substr(begin, i - begin));
				begin = i + 1;
			}
		}

		return parts;
	}

	bool IsSettable(const reflect::FieldInfo& field)
	{
		return field.m_Container == reflect::ContainerType::NONE &&
			field.m_Type != nullptr &&
			(field.m_Flags & reflect::field_flags::TRANSIENT) == 0;
	}

	// A field located by a flag path: where it lives inside the target object, and its description.
	struct FoundField
	{
		const reflect::FieldInfo* m_Field = nullptr;
		void* m_Address = nullptr;
	};

	// Walks `path` (kebab-case segments) from `type` at `object`. Null field when a segment does not exist, or the walk ends on
	// a struct or an unsupported container.
	FoundField ResolvePath
	(
		const reflect::TypeInfo& type,
		void* object,
		std::span<const std::string_view> path,
		std::string* problem
	)
	{
		if (path.empty())
		{
			*problem = "missing field name";

			return {};
		}

		for (const reflect::FieldInfo& field : reflect::Fields(type))
		{
			if (reflect::FlagNameOfField(field.m_Name) != path[0])
			{
				continue;
			}

			void* address = static_cast<u8*>(object) + field.m_Offset;

			// The help leaves transient fields out; the parser must agree and not write a runtime-only field.
			if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
			{
				*problem = std::string("flag for ") + field.m_Name + ": a transient field is not settable";

				return {};
			}

			if (field.m_Container != reflect::ContainerType::NONE)
			{
				*problem = std::string("flag for ") + field.m_Name + ": arrays and vectors are not supported";

				return {};
			}

			if (field.m_Type == nullptr)
			{
				*problem = std::string("flag for ") + field.m_Name + ": type not resolved (registry not finalized?)";

				return {};
			}

			const bool hasSubPath = path.size() > 1;
			const bool isStruct = field.m_Type->m_Type == reflect::TypeCode::STRUCT;

			if (hasSubPath && !isStruct)
			{
				*problem = std::string(field.m_Name) + " has no sub-fields";

				return {};
			}

			if (hasSubPath)
			{
				return ResolvePath(*field.m_Type, address, path.subspan(1), problem);
			}

			if (isStruct)
			{
				*problem = std::string(field.m_Name) + " is a struct: name one of its fields";

				return {};
			}

			return { .m_Field = &field, .m_Address = address };
		}

		*problem = std::string("unknown field '") + std::string(path[0]) + "' in " + type.m_Name;

		return {};
	}

	bool ParseBool(std::string_view text, bool* out)
	{
		bool isTrue = EqualsIgnoreCase(text, "true");

		if (!isTrue)
		{
			isTrue = text == "1";
		}

		if (!isTrue)
		{
			isTrue = EqualsIgnoreCase(text, "on");
		}

		if (!isTrue)
		{
			isTrue = EqualsIgnoreCase(text, "yes");
		}

		if (isTrue)
		{
			*out = true;

			return true;
		}

		bool isFalse = EqualsIgnoreCase(text, "false");

		if (!isFalse)
		{
			isFalse = text == "0";
		}

		if (!isFalse)
		{
			isFalse = EqualsIgnoreCase(text, "off");
		}

		if (!isFalse)
		{
			isFalse = EqualsIgnoreCase(text, "no");
		}

		if (isFalse)
		{
			*out = false;

			return true;
		}

		return false;
	}

	// Attribute value such as "160.0f" as a double (the C++ suffix is ignored).
	bool AttributeNumber(const reflect::FieldInfo& field, const char* key, double* out)
	{
		const reflect::Attribute* attribute = FindAttribute(field.m_Attributes, field.m_AttributeCount, key);

		if (attribute == nullptr || attribute->m_Value[0] == '\0')
		{
			return false;
		}

		char* end = nullptr;
		const double value = std::strtod(attribute->m_Value, &end);
		const bool hasDigits = end != attribute->m_Value;
		const bool hasFloatSuffix = (*end == 'f' || *end == 'F') && end[1] == '\0';
		const bool isWholeText = *end == '\0' || hasFloatSuffix;

		// The text comes from our own headers, so a typo such as "1o" is a developer error: stop a debug build and
		// leave the bound off in a release build instead of silently reading it as 1.
		CORE_ASSERT_MESSAGE(hasDigits && isWholeText, "min / max attribute is not a number");

		if (!hasDigits || !isWholeText)
		{
			return false;
		}

		*out = value;

		return true;
	}

	bool IsFlagIntegerType(reflect::TypeCode typeCode)
	{
		return typeCode >= reflect::TypeCode::I8 && typeCode <= reflect::TypeCode::U64;
	}

	bool IsSignedType(reflect::TypeCode typeCode)
	{
		return typeCode >= reflect::TypeCode::I8 && typeCode <= reflect::TypeCode::I64;
	}

	// Whether a number with this sign and magnitude fits an integer type of `size` bytes.
	bool FitsInteger(reflect::TypeCode typeCode, u32 size, bool isNegative, unsigned long long magnitude)
	{
		const u32 bits = size * 8;

		if (IsSignedType(typeCode))
		{
			const unsigned long long limit = (1ull << (bits - 1)) - (isNegative ? 0ull : 1ull);

			return magnitude <= limit;
		}

		if (isNegative && magnitude != 0)
		{
			return false;
		}

		return bits >= 64 || magnitude < (1ull << bits);
	}

	bool StoreInteger(void* address, u32 size, long long value)
	{
		switch (size)
		{
			case 1:
			{
				const i8 stored = static_cast<i8>(value);
				std::memcpy(address, &stored, sizeof stored);

				return true;
			}
			case 2:
			{
				const i16 stored = static_cast<i16>(value);
				std::memcpy(address, &stored, sizeof stored);

				return true;
			}
			case 4:
			{
				const i32 stored = static_cast<i32>(value);
				std::memcpy(address, &stored, sizeof stored);

				return true;
			}
			case 8:
			{
				const i64 stored = static_cast<i64>(value);
				std::memcpy(address, &stored, sizeof stored);

				return true;
			}
			default: return false;
		}
	}

	// What converting one flag value needs: the target field, the text, and the range of its attributes.
	struct TextConversion
	{
		const FoundField& m_Found;
		const reflect::TypeInfo& m_Type;
		std::string_view m_Text;
		std::string m_ValueText; // NUL-terminated for strtod / strtoll
		std::string m_Label;
		std::string* m_Problem;
		bool m_HasMinimum;
		double m_Minimum;
		bool m_HasMaximum;
		double m_Maximum;
	};

	// Writes the reason `message` for the value into the problem and returns false.
	bool FailConversion(const TextConversion& conversion, const std::string& message)
	{
		*conversion.m_Problem = conversion.m_Label + "'" + conversion.m_ValueText + "' " + message;

		return false;
	}

	bool IsInRange(const TextConversion& conversion, double value)
	{
		// Written as "not inside" so that NaN, which compares false with everything, is outside every range.
		if ((conversion.m_HasMinimum && !(value >= conversion.m_Minimum)) ||
			(conversion.m_HasMaximum && !(value <= conversion.m_Maximum)))
		{
			return FailConversion
			(
				conversion,
				"is outside [" +
					(conversion.m_HasMinimum
						? std::to_string(conversion.m_Minimum)
						: std::string("-inf")) +
					", " +
					(conversion.m_HasMaximum
						? std::to_string(conversion.m_Maximum)
						: std::string("inf")) +
					"]"
			);
		}

		return true;
	}

	bool StoreBoolText(const TextConversion& conversion)
	{
		bool flag = false;

		if (!ParseBool(conversion.m_Text, &flag))
		{
			return FailConversion(conversion, "is not true or false");
		}

		const u8 stored = flag ? 1 : 0;
		std::memcpy(conversion.m_Found.m_Address, &stored, sizeof stored);

		return true;
	}

	// strtod also takes leading spaces, hex floats ("0x1p3") and "nan" / "inf"; a flag value is plain decimal text.
	bool IsPlainDecimalText(const std::string& text)
	{
		for (const char c : text)
		{
			const bool isDigit = c >= '0' && c <= '9';
			const bool isSymbol = c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E';

			if (!isDigit && !isSymbol)
			{
				return false;
			}
		}

		return !text.empty();
	}

	// An optional sign and digits only (strtoll would also skip leading spaces).
	bool IsPlainIntegerText(const std::string& text)
	{
		const bool isEmpty = text.empty();
		const bool hasSign = !isEmpty && (text[0] == '-' || text[0] == '+');
		const size_t firstDigit = hasSign ? size_t{ 1 } : size_t{ 0 };

		for (size_t i = firstDigit; i < text.size(); ++i)
		{
			if (text[i] < '0' || text[i] > '9')
			{
				return false;
			}
		}

		return text.size() > firstDigit;
	}

	bool StoreFloatText(const TextConversion& conversion)
	{
		const std::string& valueText = conversion.m_ValueText;
		char* end = nullptr;
		const bool isPlainText = IsPlainDecimalText(valueText);
		const double value = isPlainText ? std::strtod(valueText.c_str(), &end) : 0.0;
		const char* textEnd = valueText.c_str() + valueText.size();
		const bool isWholeText = isPlainText && end == textEnd;

		if (!isWholeText)
		{
			return FailConversion(conversion, "is not a number");
		}

		// Underflow to a denormal or zero (errno is ERANGE on some libraries) is a valid value; overflow gives infinity.
		if (!std::isfinite(value))
		{
			return FailConversion(conversion, "is too large");
		}

		if (!IsInRange(conversion, value))
		{
			return false;
		}

		if (conversion.m_Type.m_Type == reflect::TypeCode::F32)
		{
			if (!reflect::DoesNumberFitF32(value))
			{
				return FailConversion(conversion, std::string("does not fit ") + conversion.m_Type.m_Name);
			}

			const f32 stored = static_cast<f32>(value);
			std::memcpy(conversion.m_Found.m_Address, &stored, sizeof stored);
		}
		else
		{
			std::memcpy(conversion.m_Found.m_Address, &value, sizeof value);
		}

		return true;
	}

	// Reads a whole decimal number as the value ReadEnum would return for the enum. An unsigned 8-byte enum takes 0 up to
	// its largest value (the bit pattern of values above the i64 range is negative there) and refuses a minus sign; every
	// other enum is parsed signed and range-checked by the caller.
	bool ParseEnumNumber(const reflect::TypeInfo& type, const std::string& valueText, i64& number)
	{
		if (!IsPlainIntegerText(valueText))
		{
			return false;
		}

		char* end = nullptr;
		errno = 0;
		const bool isUnsignedWide = !type.m_IsEnumSigned && type.m_Size >= sizeof(i64);
		const char* textEnd = valueText.c_str() + valueText.size();

		if (isUnsignedWide)
		{
			const bool isNegative = valueText[0] == '-';
			const char* digits = valueText.c_str() + (valueText[0] == '+' ? 1 : 0);
			const unsigned long long magnitude = isNegative ? 0 : std::strtoull(digits, &end, 10);
			const bool isInRange = errno != ERANGE;
			const bool isWholeNumber = !isNegative && isInRange && end == textEnd;
			number = static_cast<i64>(magnitude);

			return isWholeNumber;
		}

		const long long signedNumber = std::strtoll(valueText.c_str(), &end, 10);
		number = static_cast<i64>(signedNumber);
		const bool isInRange = errno != ERANGE;

		return isInRange && end == textEnd;
	}

	bool IsFlagsEnum(const reflect::TypeInfo& type)
	{
		const reflect::Attribute* flagsAttribute = FindAttribute(type.m_Attributes, type.m_AttributeCount, "flags");

		if (flagsAttribute == nullptr)
		{
			return false;
		}

		// META_ENUM(flags) stores an empty value, the comment tag `.Flags = true` stores "true".
		const bool isEmptyValue = flagsAttribute->m_Value[0] == '\0';
		const bool isTrueValue = std::strcmp(flagsAttribute->m_Value, "true") == 0;

		return isEmptyValue || isTrueValue;
	}

	bool StoreEnumText(const TextConversion& conversion)
	{
		const reflect::TypeInfo& type = conversion.m_Type;
		const std::string& valueText = conversion.m_ValueText;

		for (u32 i = 0; i < type.m_EnumValueCount; ++i)
		{
			bool isMatch = EqualsIgnoreCase(type.m_EnumValues[i].m_Name, conversion.m_Text);

			if (!isMatch)
			{
				isMatch = EqualsIgnoreCase
				(
					reflect::FlagNameOfField(std::string("m_") + type.m_EnumValues[i].m_Name),
					conversion.m_Text
				);
			}

			if (isMatch)
			{
				WriteEnum(conversion.m_Found.m_Address, type, type.m_EnumValues[i].m_Value);

				return true;
			}
		}

		// A number names a declared value; only a Flags enum takes any number that fits its type (a combination of bits).
		const bool isFlagsEnum = IsFlagsEnum(type);

		i64 value = 0;
		const bool isWholeNumber = ParseEnumNumber(type, valueText, value);

		if (isWholeNumber)
		{
			const bool isDeclared = FindEnumValue(type, value) != nullptr;
			const bool doesNumberFit = reflect::DoesNumberFitEnum(type, value);
			const bool isAllowedCombination = isFlagsEnum && doesNumberFit;

			if (isDeclared || isAllowedCombination)
			{
				WriteEnum(conversion.m_Found.m_Address, type, value);

				return true;
			}
		}

		return FailConversion(conversion, std::string("is not a value of ") + type.m_Name);
	}

	bool StoreIntegerText(const TextConversion& conversion)
	{
		const reflect::TypeInfo& type = conversion.m_Type;
		const std::string& valueText = conversion.m_ValueText;
		const bool isEmpty = valueText.empty();
		const bool isNegative = !isEmpty && valueText[0] == '-';
		const bool hasSign = isNegative || (!isEmpty && valueText[0] == '+');
		const char* digits = valueText.c_str() + (hasSign ? 1 : 0);
		// strtoull skips spaces and takes a second sign, which turns " -1" into the largest u64: digits only.
		const bool startsWithDigit = *digits >= '0' && *digits <= '9';
		char* end = nullptr;
		errno = 0;
		const unsigned long long magnitude = std::strtoull(digits, &end, 10);
		const bool isOutOfRange = errno == ERANGE;
		const char* textEnd = valueText.c_str() + valueText.size();

		if (!startsWithDigit || end != textEnd || isOutOfRange)
		{
			return FailConversion(conversion, "is not an integer");
		}

		if (!FitsInteger(type.m_Type, type.m_Size, isNegative, magnitude))
		{
			return FailConversion(conversion, std::string("does not fit ") + type.m_Name);
		}

		const double asDouble = isNegative ? -static_cast<double>(magnitude) : static_cast<double>(magnitude);

		if (!IsInRange(conversion, asDouble))
		{
			return false;
		}

		// Unsigned 64-bit values above the signed range keep their bit pattern. Negated while unsigned: the
		// smallest i64 has no positive counterpart.
		const long long stored = static_cast<long long>(isNegative ? 0ull - magnitude : magnitude);

		return StoreInteger(conversion.m_Found.m_Address, type.m_Size, stored);
	}

	// Converts `text` and writes it into the field. On failure writes a one-line reason to `problem`.
	bool SetFieldFromText(const FoundField& found, std::string_view text, std::string* problem)
	{
		const reflect::FieldInfo& field = *found.m_Field;
		const reflect::TypeInfo& type = *field.m_Type;
		TextConversion conversion =
		{
			.m_Found = found,
			.m_Type = type,
			.m_Text = text,
			.m_ValueText = std::string(text),
			.m_Label = std::string("value for ") + field.m_Name + ": ",
			.m_Problem = problem,
			.m_HasMinimum = false,
			.m_Minimum = 0.0,
			.m_HasMaximum = false,
			.m_Maximum = 0.0,
		};

		conversion.m_HasMinimum = AttributeNumber(field, "min", &conversion.m_Minimum);
		conversion.m_HasMaximum = AttributeNumber(field, "max", &conversion.m_Maximum);

		switch (type.m_Type)
		{
			case reflect::TypeCode::BOOL: return StoreBoolText(conversion);
			case reflect::TypeCode::F32:
			case reflect::TypeCode::F64: return StoreFloatText(conversion);
			case reflect::TypeCode::STRING:
			{
				*static_cast<std::string*>(found.m_Address) = conversion.m_ValueText;

				return true;
			}
			case reflect::TypeCode::ENUM: return StoreEnumText(conversion);
			default: break;
		}

		if (IsFlagIntegerType(type.m_Type))
		{
			return StoreIntegerText(conversion);
		}

		*problem = conversion.m_Label + "unsupported type " + type.m_Name;

		return false;
	}

	void AppendHelp(const reflect::TypeInfo& type, const std::string& path, std::string& out)
	{
		for (const reflect::FieldInfo& field : reflect::Fields(type))
		{
			if (!IsSettable(field))
			{
				continue;
			}

			const std::string name = path + "." + reflect::FlagNameOfField(field.m_Name);

			if (field.m_Type->m_Type == reflect::TypeCode::STRUCT)
			{
				AppendHelp(*field.m_Type, name, out);
				continue;
			}

			out += "  --" + name + "=<" + field.m_Type->m_Name + ">";
			double minimum = 0.0;
			double maximum = 0.0;
			const bool hasMinimum = AttributeNumber(field, "min", &minimum);
			const bool hasMaximum = AttributeNumber(field, "max", &maximum);

			if (hasMinimum || hasMaximum)
			{
				out += "  [" + (hasMinimum ? std::to_string(minimum) : std::string("-inf")) + " .. " +
					(hasMaximum ? std::to_string(maximum) : std::string("inf")) + "]";
			}

			const reflect::Attribute* tooltip = FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");

			if (tooltip != nullptr && tooltip->m_Value[0] != '\0')
			{
				out += "  ";
				out += tooltip->m_Value;
			}

			out += '\n';
		}
	}

	// A flag split at '=' and mapped through the aliases.
	struct FlagText
	{
		std::string_view m_Name;
		std::string_view m_Value;
		bool m_HasValue = false;
	};

	FlagText SplitFlag(std::string_view argument, std::span<const reflect::CommandLineAlias> aliases)
	{
		FlagText flag;
		flag.m_Name = argument;
		const size_t equals = argument.find('=');

		if (equals != std::string_view::npos)
		{
			flag.m_Name = argument.substr(0, equals);
			flag.m_Value = argument.substr(equals + 1);
			flag.m_HasValue = true;
		}

		for (const reflect::CommandLineAlias& alias : aliases)
		{
			if (alias.m_Flag == flag.m_Name)
			{
				flag.m_Name = alias.m_Target;
				break;
			}
		}

		return flag;
	}

	// Takes the value of a flag written without "=": a bool flag reads the next argument only when it is a bool word and
	// otherwise means true; any other flag needs the next argument. `i` moves on when the next argument is used.
	bool TakeFlagValue
	(
		reflect::TypeCode typeCode,
		int argc,
		const char* const* argv,
		int& i,
		FlagText& flag,
		std::string& error
	)
	{
		const bool hasNextArgument = i + 1 < argc;

		if (typeCode != reflect::TypeCode::BOOL)
		{
			if (!hasNextArgument)
			{
				error = "--" + std::string(flag.m_Name) + " needs a value";

				return false;
			}

			flag.m_Value = argv[++i];

			return true;
		}

		bool value = false;
		bool nextIsBool = false;

		if (hasNextArgument)
		{
			nextIsBool = ParseBool(argv[i + 1], &value);
		}

		if (nextIsBool)
		{
			flag.m_Value = argv[++i];
		}
		else
		{
			flag.m_Value = "true";
		}

		return true;
	}

	// Handles one "--name[=value]" flag (without the dashes): `i` moves on when the value is the next argument.
	// On failure writes the message to `error`.
	bool ParseFlag
	(
		const reflect::Registry& registry,
		int argc,
		const char* const* argv,
		int& i,
		std::string_view argument,
		std::span<const reflect::CommandLineTarget> targets,
		std::span<const reflect::CommandLineAlias> aliases,
		std::string& error
	)
	{
		FlagText flag = SplitFlag(argument, aliases);
		const std::vector<std::string_view> path = SplitPath(flag.m_Name);
		const reflect::CommandLineTarget* target = nullptr;

		for (const reflect::CommandLineTarget& candidate : targets)
		{
			if (candidate.m_Prefix == path[0])
			{
				target = &candidate;
				break;
			}
		}

		const bool isPathTooShort = path.size() < 2;

		if (target == nullptr || isPathTooShort)
		{
			error = "unknown flag --" + std::string(flag.m_Name);

			return false;
		}

		const reflect::TypeInfo* type = FindType(registry, target->m_TypeName);

		if (type == nullptr)
		{
			error = "type " + std::string(target->m_TypeName) + " is not registered";

			return false;
		}

		std::string problem;
		const FoundField found =
			ResolvePath(*type, target->m_Object, std::span<const std::string_view>(path).subspan(1), &problem);

		if (found.m_Field == nullptr)
		{
			error = "--" + std::string(flag.m_Name) + ": " + problem;

			return false;
		}

		if (!flag.m_HasValue)
		{
			const bool hasValue = TakeFlagValue(found.m_Field->m_Type->m_Type, argc, argv, i, flag, error);

			if (!hasValue)
			{
				return false;
			}
		}

		if (!SetFieldFromText(found, flag.m_Value, &problem))
		{
			error = problem;

			return false;
		}

		return true;
	}
} // namespace

namespace reflect
{
	std::string FlagNameOfField(std::string_view fieldName)
	{
		if (fieldName.substr(0, 2) == "m_")
		{
			fieldName.remove_prefix(2);
		}

		std::string name;

		const size_t fieldNameSize = fieldName.size();

		for (size_t i = 0; i < fieldNameSize; ++i)
		{
			const char c = fieldName[i];
			// NUL stands for "no neighbour" at either end; it is neither upper nor lower case.
			const char previousChar = i > 0 ? fieldName[i - 1] : '\0';
			const char nextChar = i + 1 < fieldNameSize ? fieldName[i + 1] : '\0';
			// A capital starts a word after a lower-case letter or digit, or as the last capital of an acronym ("UIScale").
			const bool isAfterAcronym = IsUpperAscii(previousChar);
			const bool isBeforeLowerCase = nextChar >= 'a' && nextChar <= 'z';
			const bool isUpperCase = IsUpperAscii(c);
			const bool startsWord = isUpperCase && (!isAfterAcronym || isBeforeLowerCase);
			const bool isNameEmpty = name.empty();
			const char lastChar = isNameEmpty ? '\0' : name.back();

			if (startsWord && !isNameEmpty && lastChar != '-')
			{
				name += '-';
			}

			name += LowerAscii(c);
		}

		return name;
	}

	CommandLineResult ParseCommandLine
	(
		const Registry& registry,
		int argc,
		const char* const* argv,
		std::span<const CommandLineTarget> targets,
		std::span<const CommandLineAlias> aliases
	)
	{
		CommandLineResult result;

		for (int i = 1; i < argc; ++i)
		{
			std::string_view argument = argv[i];

			if (argument.substr(0, 2) != "--")
			{
				result.m_Positional.emplace_back(argument);
				continue;
			}

			argument.remove_prefix(2);

			if (argument == "help")
			{
				result.m_WantsHelp = true;
				continue;
			}

			std::string error;

			if (!ParseFlag(registry, argc, argv, i, argument, targets, aliases, error))
			{
				result.m_IsOk = false;
				result.m_Error = error;

				return result;
			}

			// `i` is at the value when that was an argument of its own; a value can end with a '=' itself
			const bool isValueEmpty = argument.find('=') + 1 == argument.size() || argv[i][0] == '\0';
			const bool isFirst = result.m_FlagWithoutValue.empty();

			if (isValueEmpty && isFirst)
			{
				result.m_FlagWithoutValue = "--" + std::string(argument.substr(0, argument.find('=')));
			}
		}

		return result;
	}

	std::string CommandLineHelp(const Registry& registry, std::span<const CommandLineTarget> targets)
	{
		std::string text = "options:\n";

		for (const CommandLineTarget& target : targets)
		{
			const reflect::TypeInfo* type = FindType(registry, target.m_TypeName);

			if (type != nullptr)
			{
				AppendHelp(*type, std::string(target.m_Prefix), text);
			}
		}

		text += "  --help  print this list\n";

		return text;
	}
} // namespace reflect
