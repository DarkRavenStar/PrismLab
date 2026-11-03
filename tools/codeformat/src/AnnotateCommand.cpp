// AnnotateCommand.cpp - `codeformat annotate`: writes fully commented copies of source files (file header) from the source and a sidecar
// notes file. The copies differ from the source only by comment lines that start with //> , so stripping those lines
// gives the source back byte for byte; --check verifies that and that every copy is up to date.
//
// Notes file (docs/notes/<path>.notes), line oriented:
//   # comment                      ignored
//   @file                          the text below goes after the file's leading // header
//   @at <substring> [#N]           the text below goes above the Nth (default first) line containing <substring>
// Text lines belong to the last directive until the next line that starts with @ or #; two leading spaces are removed.
#include "AnnotateCommand.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace codeformat
{
namespace
{
constexpr const char* NOTE_MARK = "//> ";
constexpr const char* NOTE_MARK_EMPTY = "//>";

struct Note
{
    bool m_IsFileNote = false;
    std::string m_Anchor;
    int m_OccurrenceIndex = 1;
    std::vector<std::string> m_Lines;
};

std::vector<std::string> SplitLines(std::string_view text)
{
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin <= text.size())
    {
        std::size_t end = text.find('\n', begin);
        if (end == std::string_view::npos)
        {
            if (begin < text.size())
            {
                lines.emplace_back(text.substr(begin));
            }
            break;
        }
        std::size_t stop = end;
        if (stop > begin && text[stop - 1] == '\r')
        {
            --stop;
        }
        lines.emplace_back(text.substr(begin, stop - begin));
        begin = end + 1;
    }
    return lines;
}

bool ParseNotes(std::string_view notesText, std::vector<Note>& notes, std::string& error)
{
    Note* current = nullptr;
    int lineNumber = 0;
    for (const std::string& line : SplitLines(notesText))
    {
        ++lineNumber;
        if (!line.empty() && line[0] == '#')
        {
            continue;
        }
        if (!line.empty() && line[0] == '@')
        {
            notes.emplace_back();
            current = &notes.back();
            if (line.compare(0, 5, "@file") == 0 && (line.size() == 5 || line[5] == ' '))
            {
                current->m_IsFileNote = true;
            }
            else if (line.compare(0, 4, "@at ") == 0)
            {
                std::string anchor = line.substr(4);
                const std::size_t hash = anchor.rfind(" #");
                if (hash != std::string::npos && hash + 2 < anchor.size() &&
                    std::all_of
                    (
                        anchor.begin() + static_cast<std::ptrdiff_t>(hash) + 2,
                        anchor.end(),
                        [](char c)
                        {
                            return c >= '0' && c <= '9';
                        }
                    ))
                {
                    current->m_OccurrenceIndex = std::atoi(anchor.c_str() + hash + 2);
                    anchor.resize(hash);
                }
                current->m_Anchor = anchor;
                if (anchor.empty())
                {
                    error = "notes line " + std::to_string(lineNumber) + ": @at needs a text to find";
                    return false;
                }
            }
            else
            {
                error = "notes line " + std::to_string(lineNumber) + ": unknown directive '" + line + "'";
                return false;
            }
            continue;
        }
        if (current == nullptr)
        {
            if (line.empty())
            {
                continue;
            }
            error = "notes line " + std::to_string(lineNumber) + ": text before the first @ directive";
            return false;
        }
        current->m_Lines.push_back(line.compare(0, 2, "  ") == 0 ? line.substr(2) : line);
    }
    for (Note& n : notes)
    {
        while (!n.m_Lines.empty() && n.m_Lines.back().empty())
        {
            n.m_Lines.pop_back();
        }
    }
    return true;
}

std::string GetLeadingWhitespace(const std::string& line)
{
    std::size_t n = 0;
    while (n < line.size() && (line[n] == ' ' || line[n] == '\t'))
    {
        ++n;
    }
    return line.substr(0, n);
}

bool IsNoteLine(const std::string& line)
{
    return line.compare(GetLeadingWhitespace(line).size(), 3, NOTE_MARK_EMPTY) == 0;
}

void EmitNote(const Note& n, const std::string& indent, const std::string& lineEnding, std::string& out)
{
    for (const std::string& text : n.m_Lines)
    {
        out += indent;
        out += text.empty() ? NOTE_MARK_EMPTY : (std::string(NOTE_MARK) + text);
        out += lineEnding;
    }
}
}  // namespace

bool ApplyNotes(std::string_view source, std::string_view notesText, std::string& out, std::string& error)
{
    std::vector<Note> notes;
    if (!ParseNotes(notesText, notes, error))
    {
        return false;
    }
    const std::string eol = source.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    const std::vector<std::string> lines = SplitLines(source);
    // Where each note goes: line index it is placed above.
    std::vector<std::vector<const Note*>> above(lines.size() + 1);
    for (const Note& n : notes)
    {
        std::size_t at = 0;
        if (n.m_IsFileNote)
        {
            while (at < lines.size() && lines[at].compare(0, 2, "//") == 0)
            {
                ++at;
            }
        }
        else
        {
            int seen = 0;
            bool found = false;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                if (lines[i].find(n.m_Anchor) != std::string::npos && ++seen == n.m_OccurrenceIndex)
                {
                    at = i;
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                error = "anchor not found (occurrence " + std::to_string(n.m_OccurrenceIndex) + "): " + n.m_Anchor;
                return false;
            }
        }
        above[at].push_back(&n);
    }
    out.clear();
    for (std::size_t i = 0; i <= lines.size(); ++i)
    {
        bool firstHere = true;
        for (const Note* n : above[i])
        {
            if (!firstHere)
            {
                out += (n->m_IsFileNote || i == lines.size() ? std::string() : GetLeadingWhitespace(lines[i])) +
                       NOTE_MARK_EMPTY + eol;
            }
            firstHere = false;
            EmitNote
            (
                *n,
                n->m_IsFileNote || i == lines.size() ? std::string() : GetLeadingWhitespace(lines[i]),
                eol,
                out
            );
        }
        if (i < lines.size())
        {
            out += lines[i];
            out += eol;
        }
    }
    if (!source.empty() && source.back() != '\n' && !out.empty())
    {
        out.resize(out.size() - eol.size());  // the source had no final newline: keep it that way
    }
    return true;
}

std::string StripNotes(std::string_view annotated)
{
    const std::string eol = annotated.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    std::string out;
    for (const std::string& line : SplitLines(annotated))
    {
        if (!IsNoteLine(line))
        {
            out += line;
            out += eol;
        }
    }
    if (!annotated.empty() && annotated.back() != '\n' && !out.empty())
    {
        out.resize(out.size() - eol.size());
    }
    return out;
}

namespace
{
bool ReadFileContents(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

bool WriteFileContents(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
    return static_cast<bool>(out);
}
}  // namespace

int RunAnnotate(int argc, char** argv)
{
    fs::path root = fs::current_path();
    fs::path notesDir = "docs/notes";
    fs::path outDir = "docs/annotated";
    bool check = false;
    std::vector<std::string> files;
    for (int i = 0; i < argc; ++i)
    {
        const std::string a = argv[i];
        if (a == "--check")
        {
            check = true;
        }
        else if (a == "--root" && i + 1 < argc)
        {
            root = argv[++i];
        }
        else if (a == "--notes" && i + 1 < argc)
        {
            notesDir = argv[++i];
        }
        else if (a == "--out" && i + 1 < argc)
        {
            outDir = argv[++i];
        }
        else if (!a.empty() && a[0] == '-')
        {
            std::fprintf(stderr, "codeformat annotate: unknown option '%s'\n", a.c_str());
            return 2;
        }
        else
        {
            files.push_back(a);
        }
    }
    if (notesDir.is_relative())
    {
        notesDir = root / notesDir;
    }
    if (outDir.is_relative())
    {
        outDir = root / outDir;
    }
    if (files.empty())  // every file that has a notes file
    {
        if (fs::exists(notesDir))
        {
            for (const auto& entry : fs::recursive_directory_iterator(notesDir))
            {
                if (entry.is_regular_file() && entry.path().extension() == ".notes")
                {
                    std::string rel = fs::relative(entry.path(), notesDir).generic_string();
                    rel.resize(rel.size() - std::strlen(".notes"));
                    files.push_back(rel);
                }
            }
        }
        std::sort(files.begin(), files.end());
    }
    int problems = 0;
    std::vector<std::string> compiled;
    for (const std::string& rel : files)
    {
        std::string source;
        std::string notes;
        if (!ReadFileContents(root / rel, source) || !ReadFileContents(notesDir / (rel + ".notes"), notes))
        {
            std::fprintf(stderr, "%s: source or notes file missing\n", rel.c_str());
            ++problems;
            continue;
        }
        std::string annotated;
        std::string error;
        if (!ApplyNotes(source, notes, annotated, error))
        {
            std::fprintf(stderr, "%s: %s\n", rel.c_str(), error.c_str());
            ++problems;
            continue;
        }
        if (StripNotes(annotated) != source)
        {
            std::fprintf
            (
                stderr,
                "%s: annotated copy differs from the source beyond //> lines (a note contains code?)\n",
                rel.c_str()
            );
            ++problems;
            continue;
        }
        const fs::path target = outDir / rel;
        std::string existing;
        const bool current = ReadFileContents(target, existing) && existing == annotated;
        if (check)
        {
            if (!current)
            {
                std::printf("%s: annotated copy out of date\n", rel.c_str());
                ++problems;
            }
        }
        else if (!current)
        {
            WriteFileContents(target, annotated);
            std::printf("wrote %s\n", target.generic_string().c_str());
        }
        const std::string ext = fs::path(rel).extension().string();
        if (ext == ".cpp" || ext == ".cc" || ext == ".c")
        {
            compiled.push_back(rel);
        }
    }
    // CMake list of the copies that are translation units (docs/annotated/CMakeLists.txt includes it).
    std::string list = "# Generated by `codeformat annotate`; do not edit.\nset(PRISMLAB_ANNOTATED_SOURCES\n";
    for (const std::string& rel : compiled)
    {
        list += "    " + rel + "\n";
    }
    list += ")\n";
    std::string existingList;
    if (check)
    {
        if (!ReadFileContents(outDir / "sources.cmake", existingList) || existingList != list)
        {
            std::printf("sources.cmake out of date\n");
            ++problems;
        }
    }
    else if (!ReadFileContents(outDir / "sources.cmake", existingList) || existingList != list)
    {
        WriteFileContents(outDir / "sources.cmake", list);
    }
    return problems == 0 ? 0 : 1;
}
}  // namespace codeformat
