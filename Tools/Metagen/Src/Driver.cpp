// Tools/Metagen/Src/Driver.cpp
// One metagen run over a file list: cache check, parallel parse + emit, write-if-changed, registry, depfile, stamp.
//
// Per input: stat it. When size and modification time equal the cache manifest's and the output exists, it is a hit and the
// file is not opened. Otherwise the file is read and hashed (content + tool version + options); an equal hash (a touched but
// unchanged file) is still a hit. Only real changes are parsed and emitted, and an output is written only when its bytes
// differ, so the build system does not recompile an unchanged output.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>

#include "FileIO.h"
#include "Metagen.h"
#include "ParallelFor.h"
#include "ProfileZone.h"

namespace metagen
{
	namespace fs = std::filesystem;

	namespace
	{
		constexpr std::string_view CACHE_MAGIC = "metagen-cache 6";
		// below this, thread start-up costs more than it saves
		constexpr size_t PARALLEL_MIN_FILES = 4;

		uint64_t Mix(uint64_t hash)
		{
			hash ^= hash >> 33;
			hash *= 0xff51afd7ed558ccdull;
			hash ^= hash >> 33;
			hash *= 0xc4ceb9fe1a85ec53ull;
			hash ^= hash >> 33;

			return hash;
		}

		using toolscommon::ReadFileContents;
		using toolscommon::WriteFileContents;
		using toolscommon::WriteIfChanged;

		std::string NormalizePath(const fs::path& p)
		{
			std::string s = p.lexically_normal().generic_string();

			return s;
		}

		// A tagged type of a header: its qualified name and where it is declared. Kept in the cache so the duplicate check sees the
		// types of files that were not parsed in this run.
		struct CachedType
		{
			std::string m_QualifiedName;
			uint32_t m_Line = 0;
			// the generated HLSL text of an .Hlsl struct (the HlslSource attribute); empty for other types
			std::string m_HlslSource;
		};

		// The HLSL text of a type goes on the line after it, `\t\t<text>`, with its newlines written as this character (the text
		// has none of it).
		constexpr char CACHE_NEWLINE_MARK = '\x1f';
		constexpr std::string_view CACHE_HLSL_PREFIX = "\t\t";

		std::string HLSLSourceOf(const TypeDeclaration& type)
		{
			for (const Attribute& attribute : type.m_Attributes)
			{
				if (attribute.m_Key == "HlslSource")
				{
					return attribute.m_Value;
				}
			}

			return {};
		}

		struct CacheEntry
		{
			uint64_t m_Hash = 0;
			uint64_t m_Size = 0;
			int64_t m_LastWriteTime = 0;
			// names the output that was written: a file of another name is not the result of this input as it is now
			std::string m_Stem;
			std::vector<CachedType> m_Types;
		};

		struct Job
		{
			std::string m_Input;
			std::string m_Stem;
			std::string m_Output;
			std::string m_IncludePath;
			std::string m_Source; // shown in generated comments: include path
			bool m_IsTable = false;
			uint64_t m_Size = 0;
			int64_t m_Time = 0;
			bool m_IsCacheHit = false;
			bool m_OutputExists = false;
			// results
			CacheEntry m_NewEntry;
			bool m_Succeeded = true;
			bool m_WasParsed = false;
			int m_WriteResult = 0; // 1 written (or stale in --check), 0 unchanged
			std::string m_Messages;
		};

		uint64_t OptionsSeed(const RunOptions& options)
		{
			std::string key(TOOL_VERSION);
			key += options.m_ToolHash;
			key += '|';
			key += options.m_Target;
			key += '|';
			key += options.m_IncludeRoot;

			return Fnv1a64(key);
		}

		void ProcessJob(Job& job, const RunOptions& options, uint64_t seed, const std::map<std::string, CacheEntry>& cache)
		{
			METAGEN_ZONE("metagen file");
			std::string text;
			bool read = false;
			{
				METAGEN_ZONE("read");
				read = ReadFileContents(job.m_Input, text);
			}
			if (!read)
			{
				job.m_Succeeded = false;
				job.m_Messages = job.m_Input + ": error: cannot read file\n";

				return;
			}

			{
				METAGEN_ZONE("hash");
				job.m_NewEntry.m_Hash = HashBytes(text.data(), text.size(), seed);
			}
			job.m_NewEntry.m_Size = job.m_Size;
			job.m_NewEntry.m_LastWriteTime = job.m_Time;
			job.m_NewEntry.m_Stem = job.m_Stem;
			auto found = cache.find(job.m_Input);

			const bool isKnownInput = found != cache.end() && found->second.m_Stem == job.m_Stem;
			const bool hasSameHash = isKnownInput && found->second.m_Hash == job.m_NewEntry.m_Hash;

			if (hasSameHash && job.m_OutputExists)
			{
				job.m_IsCacheHit = true; // touched, not changed
				job.m_NewEntry.m_Types = found->second.m_Types;

				return;
			}

			job.m_WasParsed = true;
			FileModel model = job.m_IsTable ? ParseTable(text) : ParseHeader(text);

			if (!model.m_Diagnostics.empty())
			{
				job.m_Succeeded = false;

				for (const Diagnostic& d : model.m_Diagnostics)
				{
					job.m_Messages += job.m_Input + ":" + std::to_string(d.m_Line) + ":" + std::to_string(d.m_Column) +
						": error: " + d.m_Message + "\n";
				}

				return;
			}

			for (const TypeDeclaration& type : model.m_Types)
			{
				job.m_NewEntry.m_Types.push_back
				(
					{
						.m_QualifiedName = type.QualifiedName(),
						.m_Line = type.m_Line,
						.m_HlslSource = HLSLSourceOf(type),
					}
				);
			}

			EmitOptions emit;
			emit.m_Target = options.m_Target;
			emit.m_IncludePath = job.m_IncludePath;
			emit.m_Stem = job.m_Stem;
			emit.m_SourcePath = job.m_Source;
			std::string out;
			{
				METAGEN_ZONE("emit");
				out = EmitFile(model, emit);
			}
			{
				// Own block: Tracy allows one zone per scope (its ZoneScopedN declares a fixed variable name).
				METAGEN_ZONE("write if changed");
				job.m_WriteResult = WriteIfChanged(job.m_Output, out, options.m_IsCheckOnly);
			}
			if (job.m_WriteResult < 0)
			{
				job.m_Succeeded = false;
				job.m_Messages = job.m_Output + ": error: cannot write file\n";
			}
		}

		// Walks a text one line at a time (the last line needs no newline).
		struct LineReader
		{
			std::string_view m_Text;
			size_t m_Position = 0;

			bool Next(std::string_view& line)
			{
				if (m_Position >= m_Text.size())
				{
					return false;
				}

				size_t end = m_Text.find('\n', m_Position);

				if (end == std::string_view::npos)
				{
					end = m_Text.size();
				}

				line = m_Text.substr(m_Position, end - m_Position);
				m_Position = end + 1;

				return true;
			}
		};

		// \t\t<hlsl text>: the generated HLSL of the type above.
		bool IsHLSLLine(std::string_view line, const CacheEntry* lastEntry)
		{
			const bool hasPrefix = line.substr(0, CACHE_HLSL_PREFIX.size()) == CACHE_HLSL_PREFIX;

			if (!hasPrefix || lastEntry == nullptr)
			{
				return false;
			}

			return !lastEntry->m_Types.empty();
		}

		void ApplyHLSLLine(std::string_view line, CacheEntry& entry)
		{
			std::string source(line.substr(CACHE_HLSL_PREFIX.size()));
			std::replace(source.begin(), source.end(), CACHE_NEWLINE_MARK, '\n');
			entry.m_Types.back().m_HlslSource = std::move(source);
		}

		// \t<line> <qualified name>: a tagged type of the entry above.
		void ApplyTypeLine(std::string_view line, CacheEntry& entry)
		{
			const std::string typeText(line.substr(1));
			unsigned declaredLine = 0;
			int typeConsumed = 0;

			const int scannedCount = std::sscanf(typeText.c_str(), "%u %n", &declaredLine, &typeConsumed);
			const bool isMalformed = scannedCount != 1 || typeConsumed <= 0;

			if (isMalformed)
			{
				return;
			}

			std::string name = typeText.substr(static_cast<size_t>(typeConsumed));
			entry.m_Types.push_back
			(
				{
					.m_QualifiedName = std::move(name),
					.m_Line = declaredLine,
					.m_HlslSource = {},
				}
			);
		}

		// <hash hex> <size> <time> <output stem> <path>: starts an entry. Returns it, or nullptr when the line is not one.
		CacheEntry* ParseEntryLine(std::string_view line, std::map<std::string, CacheEntry>& cache)
		{
			unsigned long long hash = 0;
			unsigned long long size = 0;
			long long time = 0;
			int consumed = 0;
			const std::string copy(line);

			const int scannedCount = std::sscanf(copy.c_str(), "%llx %llu %lld %n", &hash, &size, &time, &consumed);
			const bool isMalformed = scannedCount != 3 || consumed <= 0;

			if (isMalformed)
			{
				return nullptr;
			}

			const std::string names = copy.substr(static_cast<size_t>(consumed));
			const size_t stemEnd = names.find(' '); // a stem is an identifier, a path may have spaces

			if (stemEnd == std::string::npos)
			{
				return nullptr;
			}

			CacheEntry e;
			e.m_Hash = hash;
			e.m_Size = size;
			e.m_LastWriteTime = time;
			e.m_Stem = names.substr(0, stemEnd);

			return &(cache[names.substr(stemEnd + 1)] = e);
		}

		std::map<std::string, CacheEntry> LoadCache(const std::string& path, uint64_t seed)
		{
			std::map<std::string, CacheEntry> cache;
			std::string text;

			if (!ReadFileContents(path, text))
			{
				return cache;
			}

			LineReader reader{ .m_Text = text };
			std::string_view line;
			char header[64];
			std::snprintf(header, sizeof(header), "%s %016llx", CACHE_MAGIC.data(), static_cast<unsigned long long>(seed));

			const bool hasHeaderLine = reader.Next(line);

			if (!hasHeaderLine || line != header)
			{
				return cache; // other tool version or options: everything is a miss
			}

			CacheEntry* lastEntry = nullptr;

			while (reader.Next(line))
			{
				if (IsHLSLLine(line, lastEntry))
				{
					ApplyHLSLLine(line, *lastEntry);
					continue;
				}

				const bool hasLine = !line.empty();
				const char firstCharacter = hasLine ? line[0] : '\0';

				if (firstCharacter == '\t' && lastEntry != nullptr)
				{
					ApplyTypeLine(line, *lastEntry);
					continue;
				}

				if (CacheEntry* parsed = ParseEntryLine(line, cache))
				{
					lastEntry = parsed;
				}
			}

			return cache;
		}

		std::string EscapeDepfilePath(const std::string& path)
		{
			std::string out;

			for (char c : path)
			{
				if (c == ' ' || c == '#')
				{
					out.push_back('\\');
				}
				else if (c == '$')
				{
					out.push_back('$');
				}

				out.push_back(c);
			}

			return out;
		}

		// Serial: names.
		// Every input gets its output file here.
		// Nothing is read or written, so `--list-outputs` can print the same names a run would write.
		//
		// Names:
		//   - The output is <stem>.meta.cpp.
		//   - Two inputs may share a stem (Core/Types.h, Graph/Types.h).
		//   - Each of them then uses its include path without the extension, made an identifier, instead (Core_Types.meta.cpp).
		//
		// Cmake/Metagen.cmake:
		//   - It must know the names at configure time, before this tool exists.
		//   - So it repeats the rule and hands its names to --expect-output.
		//   - CheckExpectedOutputs below reports a mismatch, which would otherwise show up as a missing build output.
		std::vector<Job> NameJobs(const RunOptions& options, int& exitCode)
		{
			std::error_code ec;
			const fs::path includeRoot =
				options.m_IncludeRoot.empty()
					? fs::path()
					: fs::absolute(options.m_IncludeRoot, ec).lexically_normal();

			std::vector<Job> jobs;
			jobs.reserve(options.m_Inputs.size());
			std::map<std::string, int> stemCount;

			for (const std::string& input : options.m_Inputs)
			{
				Job job;
				const fs::path absolutePath = fs::absolute(input, ec).lexically_normal();
				job.m_Input = NormalizePath(absolutePath);
				job.m_IsTable = absolutePath.extension() == ".meta";
				job.m_Stem = MakeIdentifier(absolutePath.stem().string());
				std::string include = job.m_Input;

				if (!includeRoot.empty())
				{
					const fs::path relativePath = absolutePath.lexically_relative(includeRoot);

					const bool hasRelativePath = !relativePath.empty();
					const fs::path::value_type firstCharacter = hasRelativePath ? relativePath.native()[0] : '\0';

					if (hasRelativePath && firstCharacter != '.')
					{
						include = relativePath.generic_string();
					}
				}

				job.m_IncludePath = include;
				job.m_Source = include;
				++stemCount[job.m_Stem];
				jobs.push_back(std::move(job));
			}

			std::map<std::string, std::string> nameOwner;

			for (Job& job : jobs)
			{
				if (stemCount[job.m_Stem] > 1)
				{
					const size_t dot = job.m_IncludePath.find_last_of('.');
					const size_t slash = job.m_IncludePath.find_last_of('/');
					const bool hasExtension = dot != std::string::npos && (slash == std::string::npos || dot > slash);

					job.m_Stem = MakeIdentifier(hasExtension ? job.m_IncludePath.substr(0, dot) : job.m_IncludePath);
				}

				auto [it, inserted] = nameOwner.emplace(job.m_Stem, job.m_Input);

				if (!inserted)
				{
					std::fprintf
					(
						stderr,
						"%s: error: output name '%s.meta.cpp' is already used by %s (an input listed twice?)\n",
						job.m_Input.c_str(),
						job.m_Stem.c_str(),
						it->second.c_str()
					);

					job.m_Succeeded = false;
					exitCode = 2;
					continue;
				}

				job.m_Output = NormalizePath(fs::path(options.m_OutputDirectory) / (job.m_Stem + ".meta.cpp"));
			}

			return jobs;
		}

		// The names the build system promised (--expect-output <input> <file>) against the names chosen above.
		bool CheckExpectedOutputs(const RunOptions& options, const std::vector<Job>& jobs)
		{
			std::error_code ec;
			bool isMatching = true;

			for (const auto& [expectedInput, expectedOutput] : options.m_ExpectedOutputs)
			{
				const std::string input = NormalizePath(fs::absolute(expectedInput, ec).lexically_normal());

				const std::string output = NormalizePath(fs::path(expectedOutput));
				const Job* owner = nullptr;

				for (const Job& job : jobs)
				{
					if (job.m_Input == input)
					{
						owner = &job;
					}
				}

				const bool isNamed = owner != nullptr && owner->m_Output == output;

				if (!isNamed)
				{
					std::fprintf
					(
						stderr,
						"%s: error: the build system expects the output '%s', but Metagen names %s (Cmake/Metagen.cmake and the naming rule of "
						"Tools/Metagen/Src/Driver.cpp differ)\n",
						input.c_str(),
						output.c_str(),
						owner == nullptr
							? "no output for this input"
							: ("'" + owner->m_Output + "'").c_str()
					);

					isMatching = false;
				}
			}

			return isMatching;
		}
	} // namespace

	uint64_t HashBytes(const void* data, size_t size, uint64_t seed)
	{
		const unsigned char* p = static_cast<const unsigned char*>(data);
		uint64_t h = seed ^ (size * 0x9e3779b97f4a7c15ull);

		while (size >= 8)
		{
			uint64_t word;
			std::memcpy(&word, p, 8);
			h = (h ^ Mix(word)) * 0x9e3779b97f4a7c15ull;
			h = (h << 31) | (h >> 33);
			p += 8;
			size -= 8;
		}

		uint64_t tail = 0;
		std::memcpy(&tail, p, size);
		h = (h ^ Mix(tail ^ size)) * 0x9e3779b97f4a7c15ull;

		return Mix(h);
	}

	int ListOutputs(const RunOptions& options, std::FILE* to)
	{
		if (options.m_OutputDirectory.empty())
		{
			std::fprintf(stderr, "Metagen: error: --out-dir is required\n");

			return 2;
		}

		int exitCode = 0;

		for (const Job& job : NameJobs(options, exitCode))
		{
			if (!job.m_Succeeded)
			{
				continue;
			}

			std::fprintf(to, "%s\t%s\n", job.m_Input.c_str(), job.m_Output.c_str());
		}

		return exitCode;
	}

	namespace
	{
		// Everything one Run shares between its stages.
		struct RunState
		{
			RunState(const RunOptions& options, RunStats& stats)
				: m_Options(options)
				, m_Stats(stats)
			{
			}

			const RunOptions& m_Options;
			RunStats& m_Stats;
			int m_ExitCode = 0;
			uint64_t m_Seed = 0;
			std::string m_CachePath;
			std::string m_RegistryPath;
			std::map<std::string, CacheEntry> m_Cache;
			std::vector<Job> m_Jobs;
		};

		// Drops the jobs that already failed (a name clash, a missing input).
		void RemoveFailedJobs(std::vector<Job>& jobs)
		{
			jobs.erase
			(
				std::remove_if
				(
					jobs.begin(),
					jobs.end(),
					[](const Job& job)
					{
						return !job.m_Succeeded;
					}
				),
				jobs.end()
			);
		}

		// Serial: loads the cache, names the jobs and checks the names the build system expects. False means the run must stop.
		bool PrepareJobs(RunState& state)
		{
			// a check compares every output with what its input gives: a cache hit would not see an output that was edited
			if (state.m_Options.m_UseCache && !state.m_Options.m_IsCheckOnly)
			{
				METAGEN_ZONE("load cache");
				state.m_Cache = LoadCache(state.m_CachePath, state.m_Seed);
			}

			state.m_Jobs = NameJobs(state.m_Options, state.m_ExitCode);

			if (!CheckExpectedOutputs(state.m_Options, state.m_Jobs))
			{
				return false;
			}

			RemoveFailedJobs(state.m_Jobs);

			return true;
		}

		// The outputs that exist: one listing of the output folder instead of one query per output.
		std::set<std::string> ListExistingOutputs(const std::string& outputDirectory)
		{
			std::error_code ec;
			std::set<std::string> existingOutputs;

			for (const fs::directory_entry& entry : fs::directory_iterator(outputDirectory, ec))
			{
				existingOutputs.insert(NormalizePath(entry.path()));
			}

			return existingOutputs;
		}

		// Stat-based hit test of one job (directory_entry caches size and time). False when the input is not a regular file.
		bool StatJob(Job& job, const std::set<std::string>& existingOutputs, const std::map<std::string, CacheEntry>& cache)
		{
			std::error_code ec;
			const fs::directory_entry entry(fs::path(job.m_Input), ec);

			if (ec)
			{
				return false;
			}

			const bool isRegularFile = entry.is_regular_file(ec);

			if (!isRegularFile)
			{
				return false;
			}

			job.m_Size = static_cast<uint64_t>(entry.file_size(ec));
			job.m_Time = static_cast<int64_t>(entry.last_write_time(ec).time_since_epoch().count());
			job.m_OutputExists = existingOutputs.count(job.m_Output) != 0;
			auto found = cache.find(job.m_Input);

			const bool isKnownInput = found != cache.end() && found->second.m_Stem == job.m_Stem;
			const bool isSameStat =
				isKnownInput && found->second.m_Size == job.m_Size && found->second.m_LastWriteTime == job.m_Time;

			if (isSameStat && job.m_OutputExists)
			{
				job.m_IsCacheHit = true;
				job.m_NewEntry = found->second;
			}

			return true;
		}

		// Serial: stat-based hits, one attribute query per input.
		void StatJobs(RunState& state)
		{
			const std::set<std::string> existingOutputs = ListExistingOutputs(state.m_Options.m_OutputDirectory);

			for (Job& job : state.m_Jobs)
			{
				if (StatJob(job, existingOutputs, state.m_Cache))
				{
					continue;
				}

				std::fprintf(stderr, "%s: error: input file not found\n", job.m_Input.c_str());
				job.m_Succeeded = false;
				state.m_ExitCode = 2;
			}

			RemoveFailedJobs(state.m_Jobs);
			state.m_Stats.m_FileCount = static_cast<uint32_t>(state.m_Jobs.size());
		}

		// Parallel: everything that was not a stat hit.
		void ProcessPendingJobs(RunState& state)
		{
			std::vector<Job*> pendingJobs;

			for (Job& job : state.m_Jobs)
			{
				if (!job.m_IsCacheHit)
				{
					pendingJobs.push_back(&job);
				}
			}

			if (pendingJobs.size() < PARALLEL_MIN_FILES)
			{
				for (Job* job : pendingJobs)
				{
					ProcessJob(*job, state.m_Options, state.m_Seed, state.m_Cache);
				}

				return;
			}

			const unsigned workers = toolscommon::ResolveWorkerCount(state.m_Options.m_JobCount, pendingJobs.size());

			toolscommon::ParallelFor
			(
				pendingJobs.size(),
				workers,
				[&](std::size_t index, unsigned)
				{
					ProcessJob(*pendingJobs[index], state.m_Options, state.m_Seed, state.m_Cache);
				}
			);
		}

		// Serial: two tagged types with one qualified name. Files are parsed one by one, so only here can both be seen; at run
		// time the second registration would replace the first without a message (one-definition-rule violation, or a name-hash
		// collision between two different types). Cache hits take their names from the cache.
		void CheckDuplicateTypes(RunState& state)
		{
			std::map<std::string, std::pair<const Job*, uint32_t>> definedAt;

			for (const Job& job : state.m_Jobs)
			{
				if (!job.m_Succeeded)
				{
					continue;
				}

				for (const CachedType& type : job.m_NewEntry.m_Types)
				{
					auto [place, isFirst] = definedAt.emplace(type.m_QualifiedName, std::make_pair(&job, type.m_Line));

					if (isFirst)
					{
						continue;
					}

					std::fprintf
					(
						stderr,
						"%s:%u: error: type '%s' is also defined at %s:%u: two tagged types cannot share a qualified name\n",
						job.m_Input.c_str(),
						type.m_Line,
						type.m_QualifiedName.c_str(),
						place->second.first->m_Input.c_str(),
						place->second.second
					);

					++state.m_Stats.m_Errors;
					state.m_ExitCode = 2;
				}
			}
		}

		// Prints "wrote <file>" (or "stale <file>" in --check) when the options ask for it.
		void ReportWrite(const RunOptions& options, const std::string& path)
		{
			if (!options.m_IsVerbose && !options.m_IsCheckOnly)
			{
				return;
			}

			std::printf("%s %s\n", options.m_IsCheckOnly ? "stale" : "wrote", path.c_str());
		}

		// True when the job's cache entry differs from the one the manifest has (or has none).
		bool IsCacheEntryChanged(const RunState& state, const Job& job)
		{
			auto found = state.m_Cache.find(job.m_Input);

			const bool isKnownEntry = found != state.m_Cache.end();

			if (!isKnownEntry)
			{
				return true;
			}

			const CacheEntry& knownEntry = found->second;

			return knownEntry.m_Hash != job.m_NewEntry.m_Hash ||
				knownEntry.m_Size != job.m_NewEntry.m_Size ||
				knownEntry.m_Stem != job.m_NewEntry.m_Stem ||
				knownEntry.m_LastWriteTime != job.m_NewEntry.m_LastWriteTime;
		}

		// Serial: counts and messages per job, in input order. Returns whether the cache manifest must be rewritten; stems gets the
		// output stems of every job.
		bool ReportJobs(RunState& state, std::vector<std::string>& stems)
		{
			bool cacheChanged = false;
			stems.reserve(state.m_Jobs.size());

			for (const Job& job : state.m_Jobs)
			{
				stems.push_back(job.m_Stem);
				state.m_Stats.m_CacheHits += job.m_IsCacheHit ? 1 : 0;
				state.m_Stats.m_ParsedCount += job.m_WasParsed ? 1 : 0;

				if (!job.m_Succeeded)
				{
					std::fputs(job.m_Messages.c_str(), stderr);
					++state.m_Stats.m_Errors;
					state.m_ExitCode = 2;
					continue;
				}

				if (job.m_WriteResult == 1)
				{
					++state.m_Stats.m_WrittenCount;
					ReportWrite(state.m_Options, job.m_Output);
				}

				cacheChanged |= IsCacheEntryChanged(state, job);
			}

			cacheChanged |= state.m_Cache.size() != state.m_Jobs.size();

			return cacheChanged;
		}

		// Every .Hlsl struct of this target (parsed this run or cached), one shader include. Written only when the bytes change.
		void WriteHLSLHeader(RunState& state)
		{
			std::vector<HLSLStruct> structs;

			for (const Job& job : state.m_Jobs)
			{
				for (const CachedType& type : job.m_NewEntry.m_Types)
				{
					if (!type.m_HlslSource.empty())
					{
						structs.push_back({ .m_QualifiedName = type.m_QualifiedName, .m_Source = type.m_HlslSource });
					}
				}
			}

			std::sort
			(
				structs.begin(),
				structs.end(),
				[](const HLSLStruct& a, const HLSLStruct& b)
				{
					return a.m_QualifiedName < b.m_QualifiedName;
				}
			);

			const int hlslWrite = WriteIfChanged
			(
				state.m_Options.m_HlslHeader,
				EmitHLSLHeader(state.m_Options.m_Target, structs),
				state.m_Options.m_IsCheckOnly
			);

			if (hlslWrite < 0)
			{
				std::fprintf(stderr, "%s: error: cannot write file\n", state.m_Options.m_HlslHeader.c_str());

				state.m_ExitCode = 2;
			}
			else if (hlslWrite == 1)
			{
				++state.m_Stats.m_WrittenCount;
				ReportWrite(state.m_Options, state.m_Options.m_HlslHeader);
			}
		}

		// Writes the registry and (when asked) the HLSL header, and reports the registry result.
		void WriteRegistryAndHeaders(RunState& state, const std::vector<std::string>& stems)
		{
			const int registryWrite = [&]
			{
				METAGEN_ZONE("registry");

				return WriteIfChanged
				(
					state.m_RegistryPath,
					EmitRegistry(state.m_Options.m_Target, stems),
					state.m_Options.m_IsCheckOnly
				);
			}();

			const bool hasHlslHeader = !state.m_Options.m_HlslHeader.empty();

			if (hasHlslHeader && registryWrite >= 0)
			{
				WriteHLSLHeader(state);
			}

			if (registryWrite < 0)
			{
				std::fprintf(stderr, "%s: error: cannot write file\n", state.m_RegistryPath.c_str());

				state.m_ExitCode = 2;
			}
			else if (registryWrite == 1)
			{
				++state.m_Stats.m_WrittenCount;
				ReportWrite(state.m_Options, state.m_RegistryPath);
			}
		}

		// The manifest text of one job: its entry line, then its tagged types (and their HLSL text).
		void AppendCacheEntry(std::string& text, const Job& job)
		{
			char line[128];
			std::snprintf
			(
				line,
				sizeof(line),
				"%016llx %llu %lld ",
				static_cast<unsigned long long>(job.m_NewEntry.m_Hash),
				static_cast<unsigned long long>(job.m_NewEntry.m_Size),
				static_cast<long long>(job.m_NewEntry.m_LastWriteTime)
			);

			text += line;
			text += job.m_NewEntry.m_Stem + ' ' + job.m_Input;
			text += '\n';

			for (const CachedType& type : job.m_NewEntry.m_Types)
			{
				text += '\t' + std::to_string(type.m_Line) + ' ' + type.m_QualifiedName + '\n';

				if (type.m_HlslSource.empty())
				{
					continue;
				}

				std::string source = type.m_HlslSource;
				std::replace(source.begin(), source.end(), '\n', CACHE_NEWLINE_MARK);
				text += std::string(CACHE_HLSL_PREFIX) + source + '\n';
			}
		}

		// Rewrites the cache manifest from the jobs of this run (failed jobs are left out and retried next run).
		void SaveCache(const RunState& state)
		{
			std::string text;
			char line[128];
			std::snprintf
			(
				line,
				sizeof(line),
				"%s %016llx\n",
				CACHE_MAGIC.data(),
				static_cast<unsigned long long>(state.m_Seed)
			);

			text += line;

			for (const Job& job : state.m_Jobs)
			{
				if (job.m_Succeeded)
				{
					AppendCacheEntry(text, job);
				}
			}

			// The cache only speeds up the next run: a failed write is reported and the run goes on.
			if (!WriteFileContents(state.m_CachePath, text))
			{
				std::fprintf
				(
					stderr,
					"%s: warning: cannot write the cache; the next run reads every header again\n",
					state.m_CachePath.c_str()
				);
			}
		}

		// The Makefile-style depfile: the stamp (or the registry) depends on every input.
		void WriteDepfile(RunState& state)
		{
			std::error_code ec;
			std::string text = EscapeDepfilePath
			(
				state.m_Options.m_Stamp.empty()
					? state.m_RegistryPath
					: NormalizePath(fs::absolute(state.m_Options.m_Stamp, ec))
			) +
				":";

			for (const Job& job : state.m_Jobs)
			{
				text += " \\\n  " + EscapeDepfilePath(job.m_Input);
			}

			text += "\n";

			// An old depfile hides a header added since, so the build would not rerun metagen: a failed write fails the run.
			if (WriteIfChanged(state.m_Options.m_Depfile, text, false) < 0)
			{
				std::fprintf(stderr, "%s: error: cannot write file\n", state.m_Options.m_Depfile.c_str());

				state.m_ExitCode = 2;
			}
		}

		double SecondsSince(std::chrono::steady_clock::time_point start)
		{
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		}
	} // namespace

	int Run(const RunOptions& options, RunStats& stats)
	{
		METAGEN_ZONE("metagen run");
		const auto start = std::chrono::steady_clock::now();

		if (options.m_OutputDirectory.empty())
		{
			std::fprintf(stderr, "Metagen: error: --out-dir is required\n");

			return 2;
		}

		if (!options.m_IsCheckOnly)
		{
			std::error_code ec;
			fs::create_directories(options.m_OutputDirectory, ec);
		}

		RunState state(options, stats);
		state.m_Seed = OptionsSeed(options);
		const std::string targetId = MakeIdentifier(options.m_Target);
		state.m_CachePath = NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".metagen-cache"));

		state.m_RegistryPath = NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".registry.meta.cpp"));

		if (!PrepareJobs(state))
		{
			return 2;
		}

		StatJobs(state);
		ProcessPendingJobs(state);
		CheckDuplicateTypes(state);

		// Serial: report, registry, cache, depfile, stamp.
		std::vector<std::string> stems;
		const bool cacheChanged = ReportJobs(state, stems);
		std::sort(stems.begin(), stems.end());
		WriteRegistryAndHeaders(state, stems);

		if (options.m_IsCheckOnly)
		{
			stats.m_Seconds = SecondsSince(start);

			return state.m_ExitCode ? state.m_ExitCode : (stats.m_WrittenCount ? 1 : 0);
		}

		if (cacheChanged && options.m_UseCache)
		{
			SaveCache(state);
		}

		if (!options.m_Depfile.empty())
		{
			WriteDepfile(state);
		}

		const bool hasStamp = !options.m_Stamp.empty();

		if (hasStamp && state.m_ExitCode == 0)
		{
			// Touched on every successful run; without it the build reruns metagen every time.
			if (!WriteFileContents(options.m_Stamp, ""))
			{
				std::fprintf(stderr, "%s: error: cannot write file\n", options.m_Stamp.c_str());

				state.m_ExitCode = 2;
			}
		}

		stats.m_Seconds = SecondsSince(start);

		return state.m_ExitCode;
	}
} // namespace metagen
