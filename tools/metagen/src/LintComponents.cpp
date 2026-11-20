// tools/metagen/src/LintComponents.cpp
// metagen --lint-components: entity store components are created only as designated values handed to the entity store.
//
// The rule (engine/entities/README.md, "Creating components"): a type marked ENTITIES_COMPONENT() / ENTITIES_TAG() / ENTITIES_SINGLETON()
// is written as a designated value, `LightComponent{ .m_Intensity = 2.0f }`, and only as an argument of a creation call
// (commands.Add(entity, ...), SpawnRow(...), AddSingleton(world, ...)); the backend moves it into its row. The compiler
// cannot enforce either half (designated initialisers need an aggregate, and an aggregate cannot hide its constructor),
// so this pass does, before the build, and fails it with file:line.
//
// Findings, one per site:
//   positional-braces  `LightComponent{ 1.0f }` or `LightComponent light{ 1.0f }`: the first thing after { must be a
//                      .designator or }
//   parenthesised      `LightComponent(1.0f)`: positional, and narrowing is allowed
//   named-value        `LightComponent light{ ... };` / `LightComponent light;` / `LightComponent light = ...;`: a component
//                      held in a variable or member outside the entity store
//   outside-creation   `LightComponent{ .m_Type = ... }` that is not an argument of a creation call
// A line that carries the comment `lint-ok: <why>` is skipped. A type marked with `.CreationLintExempt = "<why>"`
// (a meta::Struct designator) is also a plain value of non-entity store code: only positional-braces and parenthesised apply.
//
// How a name is matched: by the namespaces the file is in, its `using namespace` lines and the qualifier written before
// the name, so `ProbeComponent` inside `namespace entities_systest` is not `scene::ProbeComponent`. The scan works on
// metagen's own tokens (no preprocessor, comments skipped), one file at a time.
#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <FileIo.h>

#include "Lexer.h"
#include "Metagen.h"

namespace metagen
{
namespace
{
// The creation calls of the entity store (engine/entities/CommandBuffer.h, Views.h, World.h); --creation-call adds more.
constexpr std::string_view DEFAULT_CREATION_CALLS[] = { "Add", "AddComponent", "Spawn", "SpawnRow", "AddSingleton", "SetSingleton" };
constexpr std::string_view LINT_OK = "lint-ok:";

std::string Join(const std::vector<std::string>& parts)
{
    std::string out;
    for (const std::string& part : parts)
    {
        out += out.empty() ? part : "::" + part;
    }
    return out;
}

// The 1-based lines whose text holds `lint-ok:` (the lexer drops comments, so the raw text is searched).
std::set<uint32_t> LintOkLines(std::string_view text)
{
    std::set<uint32_t> lines;
    uint32_t line = 1;
    size_t lineBegin = 0;
    for (size_t i = 0; i <= text.size(); ++i)
    {
        if (i == text.size() || text[i] == '\n')
        {
            if (text.substr(lineBegin, i - lineBegin).find(LINT_OK) != std::string_view::npos)
            {
                lines.insert(line);
            }
            ++line;
            lineBegin = i + 1;
        }
    }
    return lines;
}

class ComponentLinter
{
public:
    ComponentLinter(const std::vector<Token>& tokens, const std::vector<MarkedType>& marked, const std::vector<std::string>& calls)
        : m_Tokens(tokens)
        , m_Marked(marked)
        , m_Calls(calls)
    {
    }

    std::vector<Diagnostic> Run(const std::set<uint32_t>& lintOkLines);

private:
    struct Scope
    {
        bool m_IsNamespace = false;
        std::string m_Name;  // "" for an anonymous namespace or a plain block
    };

    const Token& At(size_t index) const
    {
        return index < m_Tokens.size() ? m_Tokens[index] : m_Tokens.back();
    }

    std::string CurrentNamespace() const
    {
        std::vector<std::string> names;
        for (const Scope& scope : m_Scopes)
        {
            if (scope.m_IsNamespace && !scope.m_Name.empty())
            {
                names.push_back(scope.m_Name);
            }
        }
        return Join(names);
    }

    const MarkedType* Match(size_t index, size_t& qualifierBegin) const;
    bool IsCreationArgument(size_t index) const;
    void Report(const Token& at, const MarkedType& type, std::string_view rule, std::string message);

    const std::vector<Token>& m_Tokens;
    const std::vector<MarkedType>& m_Marked;
    const std::vector<std::string>& m_Calls;
    std::vector<Scope> m_Scopes;
    std::vector<std::string> m_UsingNamespaces;
    std::vector<Diagnostic> m_Findings;
};

// The marked type that the identifier at `index` names, or null. `qualifierBegin` is the first token of a written
// qualifier (a::b::Name), or `index` when there is none.
const MarkedType* ComponentLinter::Match(size_t index, size_t& qualifierBegin) const
{
    const std::string_view name = m_Tokens[index].m_Text;
    std::vector<std::string> qualifier;
    qualifierBegin = index;
    bool isGlobal = false;
    while (qualifierBegin >= 2 && m_Tokens[qualifierBegin - 1].Is("::") && m_Tokens[qualifierBegin - 2].m_Type == TokenType::IDENTIFIER)
    {
        qualifier.insert(qualifier.begin(), std::string(m_Tokens[qualifierBegin - 2].m_Text));
        qualifierBegin -= 2;
    }
    if (qualifierBegin >= 1 && m_Tokens[qualifierBegin - 1].Is("::"))
    {
        isGlobal = true;
        --qualifierBegin;
    }
    const std::string written = Join(qualifier);
    const std::string current = CurrentNamespace();
    for (const MarkedType& type : m_Marked)
    {
        if (type.m_Name != name)
        {
            continue;
        }
        if (!qualifier.empty() || isGlobal)
        {
            // Qualified: as written, or relative to the namespace the code is in (scene::entities inside scene).
            if (written == type.m_Namespace || (!isGlobal && !current.empty() && current + "::" + written == type.m_Namespace))
            {
                return &type;
            }
            continue;
        }
        if (type.m_Namespace.empty() || current == type.m_Namespace || current.rfind(type.m_Namespace + "::", 0) == 0)
        {
            return &type;
        }
        for (const std::string& used : m_UsingNamespaces)
        {
            if (used == type.m_Namespace)
            {
                return &type;
            }
        }
    }
    return nullptr;
}

// True when the value at `index` is directly an argument of a creation call: the nearest unclosed bracket before it is
// the ( of Name(...) or Name<...>(...) with Name one of the creation calls.
bool ComponentLinter::IsCreationArgument(size_t index) const
{
    int depth = 0;
    for (size_t i = index; i-- > 0;)
    {
        const Token& token = m_Tokens[i];
        if (token.Is(')') || token.Is(']') || token.Is('}'))
        {
            ++depth;
            continue;
        }
        if (!(token.Is('(') || token.Is('[') || token.Is('{')))
        {
            continue;
        }
        if (depth > 0)
        {
            --depth;
            continue;
        }
        if (!token.Is('(') || i == 0)
        {
            return false;
        }
        size_t callee = i - 1;
        if (m_Tokens[callee].Is('>'))
        {
            // Add<LightComponent>(...): skip the template argument list.
            int angle = 0;
            for (;; --callee)
            {
                angle += m_Tokens[callee].Is('>') ? 1 : m_Tokens[callee].Is('<') ? -1 : 0;
                if (angle == 0 || callee == 0)
                {
                    break;
                }
            }
            if (callee == 0)
            {
                return false;
            }
            --callee;
        }
        for (const std::string& call : m_Calls)
        {
            if (m_Tokens[callee].m_Type == TokenType::IDENTIFIER && m_Tokens[callee].m_Text == call)
            {
                return true;
            }
        }
        return false;
    }
    return false;
}

void ComponentLinter::Report(const Token& at, const MarkedType& type, std::string_view rule, std::string message)
{
    Diagnostic diagnostic;
    diagnostic.m_Line = at.m_Line;
    diagnostic.m_Column = at.m_Column;
    diagnostic.m_Message = std::move(message) + " (" + type.Qualified() + ", engine/entities/README.md \"Creating components\") [" +
                           std::string(rule) + "]";
    m_Findings.push_back(std::move(diagnostic));
}

std::vector<Diagnostic> ComponentLinter::Run(const std::set<uint32_t>& lintOkLines)
{
    for (size_t i = 0; i < m_Tokens.size() && m_Tokens[i].m_Type != TokenType::END_OF_TEXT; ++i)
    {
        const Token& token = m_Tokens[i];
        if (token.Is("namespace"))
        {
            // namespace a::b {   |   namespace {   |   namespace x = y;
            size_t j = i + 1;
            std::vector<std::string> names;
            while (At(j).m_Type == TokenType::IDENTIFIER || At(j).Is("::"))
            {
                if (At(j).m_Type == TokenType::IDENTIFIER)
                {
                    names.push_back(std::string(At(j).m_Text));
                }
                ++j;
            }
            if (At(j).Is('{'))
            {
                m_Scopes.push_back(Scope{ true, Join(names) });
                i = j;
            }
            continue;
        }
        if (token.Is("using") && At(i + 1).Is("namespace"))
        {
            size_t j = i + 2;
            std::vector<std::string> names;
            while (At(j).m_Type == TokenType::IDENTIFIER || At(j).Is("::"))
            {
                if (At(j).m_Type == TokenType::IDENTIFIER)
                {
                    names.push_back(std::string(At(j).m_Text));
                }
                ++j;
            }
            m_UsingNamespaces.push_back(Join(names));
            i = j;
            continue;
        }
        if (token.Is('{'))
        {
            m_Scopes.push_back(Scope{});
            continue;
        }
        if (token.Is('}'))
        {
            if (!m_Scopes.empty())
            {
                m_Scopes.pop_back();
            }
            continue;
        }
        if (token.m_Type != TokenType::IDENTIFIER || lintOkLines.count(token.m_Line) != 0)
        {
            continue;
        }
        size_t qualifierBegin = i;
        const MarkedType* type = Match(i, qualifierBegin);
        if (type == nullptr)
        {
            continue;
        }
        const Token& before = qualifierBegin > 0 ? m_Tokens[qualifierBegin - 1] : m_Tokens.back();
        const Token& next = At(i + 1);
        const bool isMemberAccess = before.Is('.') || (before.Is('>') && qualifierBegin >= 2 && m_Tokens[qualifierBegin - 2].Is('-'));
        if (before.Is("struct") || before.Is("class") || before.Is("enum") || isMemberAccess || next.Is("::"))
        {
            continue;  // the definition, a forward declaration, a member with the same name, or a nested name
        }
        const std::string name = std::string(token.m_Text);
        if (next.Is('{'))
        {
            if (!At(i + 2).Is('.') && !At(i + 2).Is('}'))
            {
                Report(token, *type, "positional-braces", "positional initialiser of " + name + ": write " + name + "{ .member = value }");
            }
            else if (!type->m_IsCreationLintExempt && !IsCreationArgument(i))
            {
                Report(token, *type, "outside-creation",
                       "a " + name + " value is created outside the entity store creation calls: pass it to Add / SpawnRow / AddSingleton");
            }
            continue;
        }
        if (next.Is('('))
        {
            Report(token, *type, "parenthesised", "parenthesised initialiser of " + name + " is positional: write " + name + "{ .member = value }");
            continue;
        }
        const Token& after = At(i + 2);
        if (next.m_Type == TokenType::IDENTIFIER && (after.Is('{') || after.Is('=') || after.Is(';')))
        {
            if (after.Is('{') && !At(i + 3).Is('.') && !At(i + 3).Is('}'))
            {
                Report(token, *type, "positional-braces", "positional initialiser of " + name + ": write " + name + "{ .member = value }");
            }
            else if (!type->m_IsCreationLintExempt)
            {
                Report(token, *type, "named-value",
                       "a " + name + " is held in '" + std::string(next.m_Text) +
                           "' outside the entity store: create it with Add / SpawnRow / AddSingleton and read it through a system");
            }
        }
    }
    return std::move(m_Findings);
}
}  // namespace

std::vector<MarkedType> CollectMarkedTypes(const FileModel& model)
{
    std::vector<MarkedType> marked;
    for (const TypeDeclaration& type : model.m_Types)
    {
        if (type.m_EntityCategory.empty())
        {
            continue;
        }
        MarkedType entry;
        entry.m_Namespace = type.m_Namespace;
        entry.m_Name = type.m_Name;
        for (const Attribute& attribute : type.m_Attributes)
        {
            entry.m_IsCreationLintExempt |= attribute.m_Key == "CreationLintExempt";
        }
        marked.push_back(std::move(entry));
    }
    return marked;
}

std::vector<Diagnostic> LintComponentCreation(std::string_view text, const std::vector<MarkedType>& marked,
                                              const std::vector<std::string>& creationCalls)
{
    const LexResult lex = Tokenize(text, false, false);
    if (lex.m_ErrorMessage)
    {
        Diagnostic diagnostic;
        diagnostic.m_Line = lex.m_ErrorLine;
        diagnostic.m_Message = lex.m_ErrorMessage;
        return { diagnostic };
    }
    std::vector<std::string> calls(std::begin(DEFAULT_CREATION_CALLS), std::end(DEFAULT_CREATION_CALLS));
    calls.insert(calls.end(), creationCalls.begin(), creationCalls.end());
    ComponentLinter linter(lex.m_Tokens, marked, calls);
    return linter.Run(LintOkLines(text));
}

int RunComponentLint(const ComponentLintOptions& options)
{
    std::vector<MarkedType> marked;
    int exitCode = 0;
    for (const std::string& header : options.m_MarkedHeaders)
    {
        std::string text;
        if (!toolscommon::ReadFileContents(header, text))
        {
            std::fprintf(stderr, "%s: error: cannot read the marked header\n", header.c_str());
            return 2;
        }
        const FileModel model = ParseHeader(text);
        const std::vector<MarkedType> found = CollectMarkedTypes(model);
        marked.insert(marked.end(), found.begin(), found.end());
    }
    size_t findings = 0;
    for (const std::string& file : options.m_Files)
    {
        std::string text;
        if (!toolscommon::ReadFileContents(file, text))
        {
            std::fprintf(stderr, "%s: error: cannot read the file\n", file.c_str());
            exitCode = 2;
            continue;
        }
        for (const Diagnostic& d : LintComponentCreation(text, marked, options.m_CreationCalls))
        {
            std::fprintf(stderr, "%s:%u:%u: error: %s\n", file.c_str(), d.m_Line, d.m_Column, d.m_Message.c_str());
            ++findings;
        }
    }
    if (findings > 0)
    {
        std::fprintf(stderr, "metagen --lint-components: %zu finding(s) in %zu file(s); a line may carry // lint-ok: <why>\n", findings,
                     options.m_Files.size());
        return exitCode == 0 ? 1 : exitCode;
    }
    if (exitCode == 0 && !options.m_Stamp.empty())
    {
        toolscommon::WriteFileContents(options.m_Stamp, "");
    }
    return exitCode;
}
}  // namespace metagen
