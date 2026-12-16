// Tools/Lint/Src/LintCache.cpp
// See LintCache.h for the file layout.

#include "LintCache.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <system_error>

#include "FastRead.h"
#include "FileIO.h"

namespace prismlint
{
	static_assert(std::endian::native == std::endian::little, "the cache file is little endian");

	namespace
	{
		constexpr std::string_view MAGIC = "PRLCACHE";
		// Bumped whenever the layout of the file or the meaning of a record changes.
		constexpr std::uint32_t FORMAT_VERSION = 2;
		constexpr std::size_t HEADER_BYTES = 8 + 4 + 4 + 8 + 8 + 8 + 8;
		// the smallest encoded items, to refuse a count that cannot fit in what is left
		constexpr std::size_t MIN_FUNCTION_BYTES = 6 * 4;
		constexpr std::size_t MIN_USE_BYTES = 2 * 4;
		constexpr std::size_t MIN_ACRONYM_BYTES = 4 * 4;
		constexpr std::size_t MIN_STRING_BYTES = 4;

		template <class T>
		void Put(std::string& out, T value)
		{
			out.append(reinterpret_cast<const char*>(&value), sizeof(T));
		}

		void PutString(std::string& out, std::string_view text)
		{
			Put<std::uint32_t>(out, static_cast<std::uint32_t>(text.size()));
			out.append(text);
		}

		void PutLines(std::string& out, const std::vector<std::uint32_t>& lines)
		{
			Put<std::uint32_t>(out, static_cast<std::uint32_t>(lines.size()));
			out.append(reinterpret_cast<const char*>(lines.data()), lines.size() * sizeof(std::uint32_t));
		}

		// Reads values out of a view; a read past its end sets the failure flag and yields zeros, so a damaged record never reads
		// outside its bytes.
		class Reader
		{
		public:
			explicit Reader(std::string_view data)
				: m_Data(data) {}

			template <class T>
			T Get()
			{
				T value{};

				if (m_Data.size() - m_At < sizeof(T))
				{
					m_IsOk = false;

					return value;
				}

				std::memcpy(&value, m_Data.data() + m_At, sizeof(T));
				m_At += sizeof(T);

				return value;
			}

			std::string_view GetBytes(std::size_t count)
			{
				if (m_Data.size() - m_At < count)
				{
					m_IsOk = false;

					return {};
				}

				const std::string_view bytes = m_Data.substr(m_At, count);
				m_At += count;

				return bytes;
			}

			std::string GetString()
			{
				return std::string(GetBytes(Get<std::uint32_t>()));
			}

			// An item count that the remaining bytes can hold at `minItemBytes` each (else the record is damaged).
			std::size_t GetCount(std::size_t minItemBytes)
			{
				const std::size_t count = Get<std::uint32_t>();

				if (count > (m_Data.size() - m_At) / minItemBytes)
				{
					m_IsOk = false;

					return 0;
				}

				return count;
			}

			bool IsOk() const
			{
				return m_IsOk;
			}

			bool IsAtEnd() const
			{
				return m_At == m_Data.size();
			}

		private:
			std::string_view m_Data;
			std::size_t m_At = 0;
			bool m_IsOk = true;
		};

		void ReadLines(Reader& reader, std::vector<std::uint32_t>& lines)
		{
			const std::size_t count = reader.GetCount(sizeof(std::uint32_t));
			lines.resize(count);
			const std::string_view bytes = reader.GetBytes(count * sizeof(std::uint32_t));

			if (reader.IsOk() && count > 0)
			{
				std::memcpy(lines.data(), bytes.data(), bytes.size());
			}
		}

		void EncodeFunctions(std::string& out, const FileFindings& findings)
		{
			Put<std::uint32_t>(out, static_cast<std::uint32_t>(findings.m_Functions.size()));

			for (const FunctionFact& function : findings.m_Functions)
			{
				PutString(out, function.m_Name);
				Put<std::uint32_t>(out, function.m_FirstLine);
				Put<std::uint32_t>(out, function.m_LastLine);
				Put<std::uint32_t>(out, function.m_Nesting.m_Depth);
				Put<std::uint32_t>(out, function.m_Nesting.m_LineOffset);
				Put<std::uint32_t>(out, static_cast<std::uint32_t>(function.m_LocalTypes.size()));

				for (const std::string& type : function.m_LocalTypes)
				{
					PutString(out, type);
				}
			}
		}

		void DecodeFunctions(Reader& reader, FileFindings& out)
		{
			out.m_Functions.resize(reader.GetCount(MIN_FUNCTION_BYTES));

			for (FunctionFact& function : out.m_Functions)
			{
				function.m_Name = reader.GetString();
				function.m_FirstLine = reader.Get<std::uint32_t>();
				function.m_LastLine = reader.Get<std::uint32_t>();
				function.m_Nesting.m_Depth = reader.Get<std::uint32_t>();
				function.m_Nesting.m_LineOffset = reader.Get<std::uint32_t>();
				function.m_LocalTypes.resize(reader.GetCount(MIN_STRING_BYTES));

				for (std::string& type : function.m_LocalTypes)
				{
					type = reader.GetString();
				}
			}
		}

		std::uint64_t FileStampOf(const std::filesystem::path& file)
		{
			std::error_code code;
			const std::uintmax_t size = std::filesystem::file_size(file, code);

			if (code)
			{
				return 0;
			}

			const auto time = std::filesystem::last_write_time(file, code).time_since_epoch();

			if (code)
			{
				return 0;
			}

			return HashBytes
			(
				std::string_view(reinterpret_cast<const char*>(&size), sizeof(size)),
				HashBytes(std::string_view(reinterpret_cast<const char*>(&time), sizeof(time)))
			);
		}

		std::filesystem::path RunningExecutable()
		{
#ifdef _WIN32
			std::wstring path(MAX_PATH, L'\0');

			for (;;)
			{
				const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));

				if (length == 0)
				{
					return {};
				}

				if (length < path.size())
				{
					path.resize(length);

					return path;
				}

				path.resize(path.size() * 2); // truncated: a longer path
			}
#else
			std::error_code code;

			return std::filesystem::read_symlink("/proc/self/exe", code);
#endif
		}
	} // namespace

	std::uint64_t EngineStamp()
	{
		static const std::uint64_t stamp = []
		{
			const std::filesystem::path executable = RunningExecutable();

			return executable.empty() ? 0 : FileStampOf(executable);
		}();

		return stamp;
	}

	void EncodeRecord(
		std::string& out,
		std::string_view path,
		const FileStamp& stamp,
		const FindingsKind& kind,
		const FileFindings& findings
	)
	{
		PutString(out, path);
		Put<std::uint64_t>(out, stamp.m_MtimeNs);
		Put<std::uint64_t>(out, stamp.m_Size);
		Put<std::uint8_t>(out, kind.m_Computed);
		Put<std::uint8_t>(out, findings.m_HasMovableAnonymous ? 1 : 0);
		Put<std::uint8_t>(out, findings.m_HasHeaderCommentViolation ? 1 : 0);
		Put<std::uint16_t>(out, static_cast<std::uint16_t>(kind.m_RegexPositions.size()));
		static const std::vector<std::uint32_t> NO_LINES;

		for (const std::uint16_t position : kind.m_RegexPositions)
		{
			Put<std::uint16_t>(out, position);
			PutLines(out, position < findings.m_RegexLines.size() ? findings.m_RegexLines[position] : NO_LINES);
		}

		if ((kind.m_Computed & COMPUTED_FUNCTIONS) != 0)
		{
			EncodeFunctions(out, findings);
		}

		if ((kind.m_Computed & COMPUTED_HOT) != 0)
		{
			Put<std::uint32_t>(out, static_cast<std::uint32_t>(findings.m_ContainerUses.size()));

			for (const ContainerUse& use : findings.m_ContainerUses)
			{
				PutString(out, use.m_Name);
				Put<std::uint32_t>(out, use.m_Line);
			}
		}

		if ((kind.m_Computed & COMPUTED_ACRONYMS) != 0)
		{
			Put<std::uint32_t>(out, static_cast<std::uint32_t>(findings.m_Acronyms.size()));

			for (const AcronymFinding& item : findings.m_Acronyms)
			{
				PutString(out, item.m_Kind);
				PutString(out, item.m_Name);
				Put<std::uint32_t>(out, item.m_Line);
				PutString(out, item.m_Problem);
			}
		}
	}

	void LintCache::Load(const std::filesystem::path& file, const CacheIdentity& identity)
	{
		m_Records.clear();
		const std::u8string utf8 = file.u8string();

		if (!toolscommon::ReadFileInto(std::string(utf8.begin(), utf8.end()), m_Blob))
		{
			return;
		}

		Reader header(m_Blob);

		if (header.GetBytes(MAGIC.size()) != MAGIC || header.Get<std::uint32_t>() != FORMAT_VERSION)
		{
			return;
		}

		CacheIdentity stored;
		stored.m_Protocol = header.Get<std::uint32_t>();
		stored.m_ConfigHash = header.Get<std::uint64_t>();
		stored.m_CodeFormatHash = header.Get<std::uint64_t>();
		stored.m_EngineStamp = header.Get<std::uint64_t>();
		const std::uint64_t count = header.Get<std::uint64_t>();

		if (!header.IsOk() || stored != identity || identity.m_EngineStamp == 0 ||
			count > (m_Blob.size() - HEADER_BYTES) / sizeof(std::uint32_t))
		{
			return;
		}

		const std::string_view blob(m_Blob);
		std::size_t at = HEADER_BYTES;
		m_Records.reserve(static_cast<std::size_t>(count));

		for (std::uint64_t i = 0; i < count; ++i)
		{
			Reader frame(blob.substr(at));
			const std::size_t size = frame.Get<std::uint32_t>();
			const std::string_view payload = frame.GetBytes(size);

			Reader body(payload);
			const std::string_view path = body.GetBytes(body.Get<std::uint32_t>());

			if (!frame.IsOk() || !body.IsOk())
			{
				m_Records.clear(); // a damaged file is no cache at all

				return;
			}

			m_Records[path] = payload;
			at += sizeof(std::uint32_t) + size;
		}
	}

	bool LintCache::Find(std::string_view path, const FileStamp& stamp, std::string_view& record) const
	{
		const auto found = m_Records.find(path);

		if (found == m_Records.end())
		{
			return false;
		}

		Reader reader(found->second);
		reader.GetBytes(reader.Get<std::uint32_t>());
		const std::uint64_t mtimeNs = reader.Get<std::uint64_t>();
		const std::uint64_t size = reader.Get<std::uint64_t>();

		if (!reader.IsOk() || mtimeNs != stamp.m_MtimeNs || size != stamp.m_Size)
		{
			return false;
		}

		record = found->second;

		return true;
	}

	bool LintCache::Decode(std::string_view record, const FindingsKind& kind, FileFindings& out)
	{
		Reader reader(record);
		reader.GetBytes(reader.Get<std::uint32_t>()); // the path
		reader.Get<std::uint64_t>(); // the stamp, already matched by Find
		reader.Get<std::uint64_t>();
		const std::uint8_t computed = reader.Get<std::uint8_t>();
		out.m_HasMovableAnonymous = reader.Get<std::uint8_t>() != 0;
		out.m_HasHeaderCommentViolation = reader.Get<std::uint8_t>() != 0;
		const std::size_t regexCount = reader.Get<std::uint16_t>();

		if (!reader.IsOk() || computed != kind.m_Computed || regexCount != kind.m_RegexPositions.size())
		{
			return false;
		}

		for (const std::uint16_t position : kind.m_RegexPositions)
		{
			if (reader.Get<std::uint16_t>() != position)
			{
				return false;
			}

			if (out.m_RegexLines.size() <= position)
			{
				out.m_RegexLines.resize(static_cast<std::size_t>(position) + 1);
			}

			ReadLines(reader, out.m_RegexLines[position]);
		}

		if ((computed & COMPUTED_FUNCTIONS) != 0)
		{
			DecodeFunctions(reader, out);
		}

		if ((computed & COMPUTED_HOT) != 0)
		{
			out.m_ContainerUses.resize(reader.GetCount(MIN_USE_BYTES));

			for (ContainerUse& use : out.m_ContainerUses)
			{
				use.m_Name = reader.GetString();
				use.m_Line = reader.Get<std::uint32_t>();
			}
		}

		if ((computed & COMPUTED_ACRONYMS) != 0)
		{
			out.m_Acronyms.resize(reader.GetCount(MIN_ACRONYM_BYTES));

			for (AcronymFinding& item : out.m_Acronyms)
			{
				item.m_Kind = reader.GetString();
				item.m_Name = reader.GetString();
				item.m_Line = reader.Get<std::uint32_t>();
				item.m_Problem = reader.GetString();
			}
		}

		return reader.IsOk() && reader.IsAtEnd();
	}

	bool LintCache::Save(
		const std::filesystem::path& file,
		const CacheIdentity& identity,
		const std::vector<std::string_view>& records
	)
	{
		std::size_t total = HEADER_BYTES;

		for (const std::string_view record : records)
		{
			total += sizeof(std::uint32_t) + record.size();
		}

		std::string out;
		out.reserve(total);
		out.append(MAGIC);
		Put<std::uint32_t>(out, FORMAT_VERSION);
		Put<std::uint32_t>(out, identity.m_Protocol);
		Put<std::uint64_t>(out, identity.m_ConfigHash);
		Put<std::uint64_t>(out, identity.m_CodeFormatHash);
		Put<std::uint64_t>(out, identity.m_EngineStamp);
		Put<std::uint64_t>(out, records.size());

		for (const std::string_view record : records)
		{
			Put<std::uint32_t>(out, static_cast<std::uint32_t>(record.size()));
			out.append(record);
		}

		return toolscommon::WriteFileContents(file.string(), out);
	}
} // namespace prismlint
