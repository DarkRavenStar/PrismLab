// Tools/Metagen/Src/Driver.cpp
// One metagen run over a file list: cache check, parallel parse + emit, write-if-changed, registry, depfile, stamp.
//
// Warm path per input (no work for the file at all): stat the input; when size and modification time equal the
// cache manifest's and the output exists, it is a hit. Otherwise the file is read and hashed (content + tool version
// + options); an equal hash (a touched but unchanged file) is still a hit. Only real changes are parsed and emitted,
// and an output is written only when its bytes differ, so the build system recompiles nothing spuriously.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "FileIo.h"
#include "Metagen.h"
#include "ParallelFor.h"
#include "ProfileZone.h"

namespace metagen
{
	namespace fs = std::filesystem;

	namespace
	{
		constexpr std::string_view CACHE_MAGIC = "metagen-cache 5";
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

		std::string HlslSourceOf(const TypeDeclaration& type)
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
			key += options.m_Target;
			key += '|';
			key += options.m_IncludeRoot;

			return Fnv1a64(key);
		}

		void ProcessJob(
			Job& job,
			const RunOptions& options,
			uint64_t seed,
			const std::map<std::string, CacheEntry>& cache
		)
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
			auto found = cache.find(job.m_Input);

			if (found != cache.end() && found->second.m_Hash == job.m_NewEntry.m_Hash &&
				job.m_OutputExists)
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
					job.m_Messages += job.m_Input + ":" + std::to_string(d.m_Line) + ":" +
						std::to_string(d.m_Column) + ": error: " + d.m_Message + "\n";
				}

				return;
			}

			for (const TypeDeclaration& type : model.m_Types)
			{
				job.m_NewEntry.m_Types.push_back
				(
					{ type.QualifiedName(), type.m_Line, HlslSourceOf(type) }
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

		std::map<std::string, CacheEntry> LoadCache(const std::string& path, uint64_t seed)
		{
			std::map<std::string, CacheEntry> cache;
			std::string text;

			if (!ReadFileContents(path, text))
			{
				return cache;
			}

			size_t pos = 0;
			auto nextLine = [&](std::string_view& line)
			{
				if (pos >= text.size())
				{
					return false;
				}

				size_t end = text.find('\n', pos);

				if (end == std::string::npos)
				{
					end = text.size();
				}

				line = std::string_view(text).substr(pos, end - pos);
				pos = end + 1;

				return true;
			};

			std::string_view line;
			char header[64];
			std::snprintf
			(
				header,
				sizeof(header),
				"%s %016llx",
				CACHE_MAGIC.data(),
				static_cast<unsigned long long>(seed)
			);

			if (!nextLine(line) || line != header)
			{
				return cache; // other tool version or options: everything is a miss
			}

			CacheEntry* lastEntry = nullptr;

			while (nextLine(line))
			{
				if (line.substr(0, CACHE_HLSL_PREFIX.size()) == CACHE_HLSL_PREFIX &&
					lastEntry != nullptr && !lastEntry->m_Types.empty())
				{
					// \t\t<hlsl text>: the generated HLSL of the type above
					std::string source(line.substr(CACHE_HLSL_PREFIX.size()));
					std::replace(source.begin(), source.end(), CACHE_NEWLINE_MARK, '\n');
					lastEntry->m_Types.back().m_HlslSource = std::move(source);
					continue;
				}

				if (!line.empty() && line[0] == '\t' && lastEntry != nullptr)
				{
					// \t<line> <qualified name>: a tagged type of the entry above
					const std::string typeText(line.substr(1));
					unsigned declaredLine = 0;
					int typeConsumed = 0;

					if (std::sscanf(typeText.c_str(), "%u %n", &declaredLine, &typeConsumed) == 1 &&
						typeConsumed > 0)
					{
						std::string name = typeText.substr(static_cast<size_t>(typeConsumed));
						lastEntry->m_Types.push_back({
							std::move(name),
							declaredLine,
							{},
						});
					}

					continue;
				}

				// <hash hex> <size> <time> <path>
				unsigned long long hash = 0;
				unsigned long long size = 0;
				long long time = 0;
				int consumed = 0;
				const std::string copy(line);

				if (std::sscanf
					(
						copy.c_str(),
						"%llx %llu %lld %n",
						&hash,
						&size,
						&time,
						&consumed
					) == 3 &&
					consumed > 0)
				{
					CacheEntry e;
					e.m_Hash = hash;
					e.m_Size = size;
					e.m_LastWriteTime = time;
					lastEntry = &(cache[copy.substr(static_cast<size_t>(consumed))] = e);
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
		// Serial: names. Every input gets its output files here, and nothing is read or written, so `--list-outputs` can print the same
		// names a run would write. The output is <stem>.meta.cpp; when two inputs share a stem (Core/BasicTypes.h, Graph/GraphTypes.h), each of
		// them uses its include path without the extension made an identifier instead (core_types.meta.cpp).
		// Cmake/Metagen.cmake must know the names at configure time, before this tool exists, so it repeats the rule and hands its names
		// to --expect-output; a mismatch is reported by CheckExpectedOutputs below instead of showing up as a missing build output.
		std::vector<Job> NameJobs(const RunOptions& options, int& exitCode)
		{
			std::error_code ec;
			const fs::path includeRoot = options.m_IncludeRoot.empty()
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

					if (!relativePath.empty() && relativePath.native()[0] != '.')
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
					const bool hasExtension =
						dot != std::string::npos && (slash == std::string::npos || dot > slash);

					job.m_Stem = MakeIdentifier
					(
						hasExtension ? job.m_IncludePath.substr(0, dot) : job.m_IncludePath
					);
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

				job.m_Output =
					NormalizePath(fs::path(options.m_OutputDirectory) / (job.m_Stem + ".meta.cpp"));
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
				const std::string input =
					NormalizePath(fs::absolute(expectedInput, ec).lexically_normal());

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
						"%s: error: the build system expects the output '%s', but metagen names %s (Cmake/Metagen.cmake and the naming rule of "
						"Tools/Metagen/Src/Driver.cpp differ)\n",
						input.c_str(),
						output.c_str(),
						owner == nullptr ? "no output for this input"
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
			std::fprintf(stderr, "metagen: error: --out-dir is required\n");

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

	int Run(const RunOptions& options, RunStats& stats)
	{
		METAGEN_ZONE("metagen run");
		const auto start = std::chrono::steady_clock::now();
		int exitCode = 0;
		std::error_code ec;

		if (options.m_OutputDirectory.empty())
		{
			std::fprintf(stderr, "metagen: error: --out-dir is required\n");

			return 2;
		}

		if (!options.m_IsCheckOnly)
		{
			fs::create_directories(options.m_OutputDirectory, ec);
		}

		const uint64_t seed = OptionsSeed(options);
		const std::string targetId = MakeIdentifier(options.m_Target);
		const std::string cachePath =
			NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".metagen-cache"));

		std::map<std::string, CacheEntry> cache;

		if (options.m_UseCache)
		{
			METAGEN_ZONE("load cache");
			cache = LoadCache(cachePath, seed);
		}

		std::vector<Job> jobs = NameJobs(options, exitCode);

		if (!CheckExpectedOutputs(options, jobs))
		{
			return 2;
		}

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

		// Outputs that exist: one listing of the output folder instead of one query per output.
		std::set<std::string> existingOutputs;

		for (const fs::directory_entry& entry :
			 fs::directory_iterator(options.m_OutputDirectory, ec))
		{
			existingOutputs.insert(NormalizePath(entry.path()));
		}

		ec.clear();

		// Serial: stat-based hits, one attribute query per input (directory_entry caches size and time).
		for (Job& job : jobs)
		{
			const fs::directory_entry entry(fs::path(job.m_Input), ec);

			if (ec || !entry.is_regular_file(ec))
			{
				std::fprintf(stderr, "%s: error: input file not found\n", job.m_Input.c_str());
				job.m_Succeeded = false;
				exitCode = 2;
				ec.clear();
				continue;
			}

			job.m_Size = static_cast<uint64_t>(entry.file_size(ec));
			job.m_Time = static_cast<int64_t>(entry.last_write_time(ec).time_since_epoch().count());
			job.m_OutputExists = existingOutputs.count(job.m_Output) != 0;
			ec.clear();
			auto found = cache.find(job.m_Input);

			if (found != cache.end() && found->second.m_Size == job.m_Size &&
				found->second.m_LastWriteTime == job.m_Time && job.m_OutputExists)
			{
				job.m_IsCacheHit = true;
				job.m_NewEntry = found->second;
			}
		}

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

		stats.m_FileCount = static_cast<uint32_t>(jobs.size());

		// Parallel: everything that was not a stat hit.
		std::vector<Job*> pendingJobs;

		for (Job& job : jobs)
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
				ProcessJob(*job, options, seed, cache);
			}
		}
		else
		{
			const unsigned workers =
				toolscommon::ResolveWorkerCount(options.m_JobCount, pendingJobs.size());

			toolscommon::ParallelFor
			(
				pendingJobs.size(),
				workers,
				[&](std::size_t index, unsigned)
				{
					ProcessJob(*pendingJobs[index], options, seed, cache);
				}
			);
		}

		// Serial: two tagged types with one qualified name. Files are parsed one by one, so only here can both be seen; at run
		// time the second registration would replace the first without a message (one-definition-rule violation, or a name-hash
		// collision between two different types). Cache hits take their names from the cache.
		{
			std::map<std::string, std::pair<const Job*, uint32_t>> definedAt;

			for (const Job& job : jobs)
			{
				if (!job.m_Succeeded)
				{
					continue;
				}

				for (const CachedType& type : job.m_NewEntry.m_Types)
				{
					auto [place, isFirst] =
						definedAt.emplace(type.m_QualifiedName, std::make_pair(&job, type.m_Line));

					if (!isFirst)
					{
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

						++stats.m_Errors;
						exitCode = 2;
					}
				}
			}
		}

		// Serial: report, registry, cache, depfile, stamp.
		bool cacheChanged = false;
		std::vector<std::string> stems;

		for (const Job& job : jobs)
		{
			stems.push_back(job.m_Stem);
			stats.m_CacheHits += job.m_IsCacheHit ? 1 : 0;
			stats.m_ParsedCount += job.m_WasParsed ? 1 : 0;

			if (!job.m_Succeeded)
			{
				std::fputs(job.m_Messages.c_str(), stderr);
				++stats.m_Errors;
				exitCode = 2;
				continue;
			}

			if (job.m_WriteResult == 1)
			{
				++stats.m_WrittenCount;

				if (options.m_IsVerbose || options.m_IsCheckOnly)
				{
					std::printf
					(
						"%s %s\n",
						options.m_IsCheckOnly ? "stale" : "wrote",
						job.m_Output.c_str()
					);
				}
			}

			auto found = cache.find(job.m_Input);
			cacheChanged |= found == cache.end() || found->second.m_Hash != job.m_NewEntry.m_Hash ||
				found->second.m_Size != job.m_NewEntry.m_Size ||
				found->second.m_LastWriteTime != job.m_NewEntry.m_LastWriteTime;
		}

		cacheChanged |= cache.size() != jobs.size();
		std::sort(stems.begin(), stems.end());
		const std::string registryPath =
			NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".registry.meta.cpp"));

		const int registryWrite = [&]
		{
			METAGEN_ZONE("registry");

			return WriteIfChanged
			(
				registryPath,
				EmitRegistry(options.m_Target, stems),
				options.m_IsCheckOnly
			);
		}();

		if (!options.m_HlslHeader.empty() && registryWrite >= 0)
		{
			// Every .Hlsl struct of this target (parsed this run or cached), one shader include. Written only when the bytes change.
			std::vector<HlslStruct> structs;

			for (const Job& job : jobs)
			{
				for (const CachedType& type : job.m_NewEntry.m_Types)
				{
					if (!type.m_HlslSource.empty())
					{
						structs.push_back({ type.m_QualifiedName, type.m_HlslSource });
					}
				}
			}

			std::sort
			(
				structs.begin(),
				structs.end(),
				[](const HlslStruct& a, const HlslStruct& b)
				{
					return a.m_QualifiedName < b.m_QualifiedName;
				}
			);

			const int hlslWrite = WriteIfChanged
			(
				options.m_HlslHeader,
				EmitHlslHeader(options.m_Target, structs),
				options.m_IsCheckOnly
			);

			if (hlslWrite < 0)
			{
				std::fprintf
				(
					stderr,
					"%s: error: cannot write file\n",
					options.m_HlslHeader.c_str()
				);

				exitCode = 2;
			}
			else if (hlslWrite == 1)
			{
				++stats.m_WrittenCount;
			}
		}

		if (registryWrite < 0)
		{
			std::fprintf(stderr, "%s: error: cannot write file\n", registryPath.c_str());
			exitCode = 2;
		}
		else if (registryWrite == 1)
		{
			++stats.m_WrittenCount;

			if (options.m_IsVerbose || options.m_IsCheckOnly)
			{
				std::printf
				(
					"%s %s\n",
					options.m_IsCheckOnly ? "stale" : "wrote",
					registryPath.c_str()
				);
			}
		}

		if (options.m_IsCheckOnly)
		{
			stats.m_Seconds =
				std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

			return exitCode ? exitCode : (stats.m_WrittenCount ? 1 : 0);
		}

		if (cacheChanged && options.m_UseCache)
		{
			std::string text;
			char line[128];
			std::snprintf
			(
				line,
				sizeof(line),
				"%s %016llx\n",
				CACHE_MAGIC.data(),
				static_cast<unsigned long long>(seed)
			);

			text += line;

			for (const Job& job : jobs)
			{
				if (!job.m_Succeeded)
				{
					continue; // retried next run
				}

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
				text += job.m_Input;
				text += '\n';

				for (const CachedType& type : job.m_NewEntry.m_Types)
				{
					text += '\t' + std::to_string(type.m_Line) + ' ' + type.m_QualifiedName + '\n';

					if (!type.m_HlslSource.empty())
					{
						std::string source = type.m_HlslSource;
						std::replace(source.begin(), source.end(), '\n', CACHE_NEWLINE_MARK);
						text += std::string(CACHE_HLSL_PREFIX) + source + '\n';
					}
				}
			}

			WriteFileContents(cachePath, text);
		}

		if (!options.m_Depfile.empty())
		{
			std::string text =
				EscapeDepfilePath
				(
					options.m_Stamp.empty() ? registryPath
											: NormalizePath(fs::absolute(options.m_Stamp, ec))
				) +
				":";

			for (const Job& job : jobs)
			{
				text += " \\\n  " + EscapeDepfilePath(job.m_Input);
			}

			text += "\n";
			WriteIfChanged(options.m_Depfile, text, false);
		}

		if (!options.m_Stamp.empty() && exitCode == 0)
		{
			WriteFileContents(options.m_Stamp, ""); // touched on every successful run
		}

		stats.m_Seconds =
			std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		return exitCode;
	}
} // namespace metagen
