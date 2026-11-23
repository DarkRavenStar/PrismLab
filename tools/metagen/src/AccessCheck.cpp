// tools/metagen/src/AccessCheck.cpp
// See AccessCheck.h. The tables are small (one row per declared component), so every check is a plain loop.
#include "AccessCheck.h"

#include <algorithm>
#include <map>
#include <string_view>

namespace
{
// The list names of an access declaration, as the `.Read = { ... }` designators and the `entities::Read<...>` aliases spell them.
constexpr std::string_view LIST_READ = "Read";
constexpr std::string_view LIST_WRITE = "Write";
constexpr std::string_view LIST_HAS = "Has";
constexpr std::string_view LIST_WITHOUT = "Without";
constexpr std::string_view LIST_OPTIONAL_READ = "OptionalRead";
constexpr std::string_view LIST_OPTIONAL_WRITE = "OptionalWrite";
constexpr std::string_view LIST_OPTIONAL_HAS = "OptionalHas";
constexpr std::string_view LIST_OPT_READ = "OptRead";  // the row-struct spellings of the three Optional* lists
constexpr std::string_view LIST_OPT_WRITE = "OptWrite";
constexpr std::string_view LIST_OPT_HAS = "OptHas";
constexpr std::string_view LIST_ADD = "Add";  // staged structural changes (command buffer): no query effect, no data hazard
constexpr std::string_view LIST_REMOVE = "Remove";
constexpr std::string_view LIST_DESTROY = "Destroy";  // a flag without a type
constexpr std::string_view LIST_READ_SINGLETON = "ReadSingleton";
constexpr std::string_view LIST_WRITE_SINGLETON = "WriteSingleton";
constexpr std::string_view LISTS[] = {
    LIST_READ,
    LIST_WRITE,
    LIST_HAS,
    LIST_WITHOUT,
    LIST_OPTIONAL_READ,
    LIST_OPTIONAL_WRITE,
    LIST_OPTIONAL_HAS,
    LIST_OPT_READ,
    LIST_OPT_WRITE,
    LIST_OPT_HAS,
    LIST_ADD,
    LIST_REMOVE,
    LIST_READ_SINGLETON,
    LIST_WRITE_SINGLETON,
};
constexpr std::string_view OPT_PREFIX = "Opt";  // the prefix of OptRead / OptWrite / OptHas and of OptionalRead / OptionalWrite / OptionalHas
constexpr std::string_view ACCESS_TEMPLATE = "Access<";

// `"text"` -> text; anything else (a constant like STAGE_REPORT) is kept as written.
std::string Unquote(std::string_view value)
{
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
    {
        value = value.substr(1, value.size() - 2);
    }
    return std::string(value);
}

bool IsSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

std::string_view Trim(std::string_view text)
{
    while (!text.empty() && IsSpace(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && IsSpace(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool IsIdentifierChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool IsList(std::string_view name)
{
    return std::find(std::begin(LISTS), std::end(LISTS), name) != std::end(LISTS);
}

// The names of a designator value: one string, or a list { "a", "b" }.
std::vector<std::string> NameList(std::string_view value)
{
    std::vector<std::string> names;
    value = Trim(value);
    if (!value.empty() && value.front() == '{' && value.back() == '}')
    {
        value = value.substr(1, value.size() - 2);
    }
    size_t begin = 0;
    for (size_t i = 0; i <= value.size(); ++i)
    {
        if (i == value.size() || value[i] == ',')
        {
            const std::string_view item = Trim(value.substr(begin, i - begin));
            if (!item.empty())
            {
                names.push_back(Unquote(item));
            }
            begin = i + 1;
        }
    }
    return names;
}

// One argument of an Access<...>: `[ns::]List<Type>` becomes { List, Type }. Anything else (an alias) gives nothing.
void AppendEntryOfArgument(std::string_view argument, std::vector<metagen::SystemAccessEntry>& entries)
{
    argument = Trim(argument);
    const size_t open = argument.find('<');
    const size_t close = argument.rfind('>');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open)
    {
        return;
    }
    std::string_view list = Trim(argument.substr(0, open));
    const size_t colons = list.rfind("::");
    if (colons != std::string_view::npos)
    {
        list = list.substr(colons + 2);
    }
    if (IsList(list))
    {
        entries.push_back(
            {
                .m_List = std::string(list),
                .m_Type = std::string(Trim(argument.substr(open + 1, close - open - 1))),
                .m_Member = {},  // only access-struct lists name a member
            }
        );
    }
}

// The entries of every `entities::Access<entities::Write<A>, entities::Read<B>, ...>` written inside a parameter type: the arguments are split
// at depth 1 (inside Access<...>), counting the < > of nested templates.
void AppendEntriesOfAccessText(std::string_view text, std::vector<metagen::SystemAccessEntry>& entries)
{
    size_t from = 0;
    for (;;)
    {
        const size_t found = text.find(ACCESS_TEMPLATE, from);
        if (found == std::string_view::npos)
        {
            return;
        }
        from = found + ACCESS_TEMPLATE.size();
        if (found > 0 && IsIdentifierChar(text[found - 1]))
        {
            continue;  // MyAccess<...>, not entities::Access<...>
        }
        int depth = 1;
        size_t argumentBegin = from;
        for (size_t i = from; i < text.size(); ++i)
        {
            const char c = text[i];
            if (c == '<')
            {
                ++depth;
            }
            else if (c == ',' && depth == 1)
            {
                AppendEntryOfArgument(text.substr(argumentBegin, i - argumentBegin), entries);
                argumentBegin = i + 1;
            }
            else if (c == '>' && --depth == 0)
            {
                AppendEntryOfArgument(text.substr(argumentBegin, i - argumentBegin), entries);
                from = i + 1;
                break;
            }
        }
    }
}

// Innermost namespace first: sim::detail + Position tries sim::detail::Position, sim::Position, Position.
std::string Resolve(const std::string& written, std::string ns, const std::set<std::string>& known, bool& isFound)
{
    isFound = true;
    for (;;)
    {
        const std::string candidate = ns.empty() ? written : ns + "::" + written;
        if (known.count(candidate) != 0)
        {
            return candidate;
        }
        if (ns.empty())
        {
            break;
        }
        const size_t colon = ns.rfind("::");
        ns = colon == std::string::npos ? std::string() : ns.substr(0, colon);
    }
    isFound = false;
    return written;
}

const metagen::AccessComponent* FindWriter(const metagen::SystemAccess& system, const std::string& name)
{
    for (const metagen::AccessComponent& component : system.m_Components)
    {
        if (component.m_Name == name && component.m_Mode == metagen::AccessMode::WRITE)
        {
            return &component;
        }
    }
    return nullptr;
}

bool HasMode(const metagen::SystemAccess& system, const std::string& name, metagen::AccessMode mode)
{
    for (const metagen::AccessComponent& component : system.m_Components)
    {
        if (component.m_Name == name && component.m_Mode == mode)
        {
            return true;
        }
    }
    return false;
}

// The system an order name (.After / .Before) means, resolved as Schedule::ResolveOrderName does: the exact name, else the one
// system whose name contains the text. Returns the written text when none or several match: the schedule refuses those at
// build time, and no edge is better than a guessed one.
std::string ResolveOrderName(const std::vector<metagen::SystemAccess>& systems, const std::string& written)
{
    const std::string* only = nullptr;
    size_t matchCount = 0;
    for (const metagen::SystemAccess& system : systems)
    {
        if (system.m_Name == written)
        {
            return written;
        }
        if (system.m_Name.find(written) != std::string::npos)
        {
            only = &system.m_Name;
            ++matchCount;
        }
    }
    return matchCount == 1 ? *only : written;
}

// Can one entity match both queries? No when one requires a component the other excludes.
bool CanOverlap(const metagen::SystemAccess& a, const metagen::SystemAccess& b)
{
    for (const metagen::AccessComponent& x : a.m_Components)
    {
        for (const metagen::AccessComponent& y : b.m_Components)
        {
            const bool isRequiredAndExcluded =
                (x.m_Presence == metagen::Presence::REQUIRED && y.m_Presence == metagen::Presence::EXCLUDED) ||
                (x.m_Presence == metagen::Presence::EXCLUDED && y.m_Presence == metagen::Presence::REQUIRED);
            if (x.m_Name == y.m_Name && isRequiredAndExcluded)
            {
                return false;
            }
        }
    }
    return true;
}

std::string Where(const metagen::SystemAccess& system)
{
    return "'" + system.m_Name + "' (" + system.m_File + "(" + std::to_string(system.m_Line) + "))";
}

std::string StageText(const metagen::SystemAccess& system)
{
    return system.m_Stage.empty() ? std::string("<default>") : system.m_Stage;
}
}  // namespace

namespace metagen
{
std::string FormatDiag(const Diag& diag)
{
    return diag.m_Path + "(" + std::to_string(diag.m_Line) + "): " + (diag.m_Severity == Severity::ERR ? "error " : "warning ") +
           diag.m_Code + ": " + diag.m_Message;
}

bool HasError(const std::vector<Diag>& diags)
{
    return std::any_of(diags.begin(), diags.end(), [](const Diag& diag) { return diag.m_Severity == Severity::ERR; });
}

std::vector<SystemAccessEntry> AccessEntriesOf(const SystemDeclaration& system)
{
    if (system.IsAccessStruct())
    {
        return system.m_AccessEntries;
    }
    std::vector<SystemAccessEntry> entries;
    for (const SystemParam& param : system.m_Params)
    {
        if (param.m_Type == SystemParamType::SINGLETON)
        {
            entries.push_back(
                {
                    .m_List = std::string(param.m_IsWrite ? LIST_WRITE_SINGLETON : LIST_READ_SINGLETON),
                    .m_Type = param.m_TypeText,
                    .m_Member = {},
                }
            );
        }
        else if (param.m_Type != SystemParamType::COMMANDS)
        {
            AppendEntriesOfAccessText(param.m_TypeText, entries);
        }
    }
    return entries;
}

SystemFacts FactsOf(const SystemDeclaration& system)
{
    SystemFacts facts;
    facts.m_Name = system.m_Name;
    facts.m_Namespace = system.m_Namespace;
    facts.m_Line = system.m_Line;
    for (const Attribute& designator : system.m_Designators)
    {
        if (designator.m_Key == "Name" || designator.m_Key == "Stage" || designator.m_Key == "After" || designator.m_Key == "Before")
        {
            facts.m_Designators.push_back(designator);
        }
    }
    facts.m_Entries = AccessEntriesOf(system);
    return facts;
}

SystemAccess BuildSystemAccess(const SystemDeclaration& system, const std::string& file, const std::set<std::string>* knownComponents)
{
    return BuildSystemAccess(FactsOf(system), file, knownComponents);
}

SystemAccess BuildSystemAccess(const SystemFacts& system, const std::string& file, const std::set<std::string>* knownComponents)
{
    SystemAccess table;
    table.m_Name = system.QualifiedName();
    table.m_File = file;
    table.m_Line = system.m_Line;
    for (const Attribute& designator : system.m_Designators)
    {
        if (designator.m_Key == "Name")
        {
            table.m_Name = Unquote(designator.m_Value);
        }
        else if (designator.m_Key == "Stage")
        {
            table.m_Stage = Unquote(designator.m_Value);
            table.m_IsStageConstant = !table.m_Stage.empty() && table.m_Stage == designator.m_Value;  // no quotes: a constant's name
        }
        else if (designator.m_Key == "After")
        {
            table.m_After = NameList(designator.m_Value);
        }
        else if (designator.m_Key == "Before")
        {
            table.m_Before = NameList(designator.m_Value);
        }
    }
    for (const SystemAccessEntry& entry : system.m_Entries)
    {
        const std::string& list = entry.m_List;
        if (list == LIST_DESTROY)
        {
            continue;  // destroys the iterated entity at the sync point: no component, no hazard
        }
        if (list == LIST_READ_SINGLETON || list == LIST_WRITE_SINGLETON)
        {
            table.m_Singletons.push_back(
                { .m_Name = entry.m_Type, .m_Id = Fnv1a32(entry.m_Type), .m_IsWrite = list == LIST_WRITE_SINGLETON }
            );
            continue;
        }
        bool isFound = true;
        std::string name = entry.m_Type;
        if (knownComponents != nullptr)
        {
            name = Resolve(entry.m_Type, system.m_Namespace, *knownComponents, isFound);
        }
        AccessComponent row;
        row.m_Name = name;
        row.m_Id = Fnv1a32(name);
        row.m_IsUnknown = !isFound;
        if (list == LIST_WRITE || list == LIST_OPTIONAL_WRITE || list == LIST_OPT_WRITE)
        {
            row.m_Mode = AccessMode::WRITE;  // OptWrite counts as a write: the scheduler orders it like Write
        }
        else if (list == LIST_READ || list == LIST_OPTIONAL_READ || list == LIST_OPT_READ)
        {
            row.m_Mode = AccessMode::READ;
        }
        else if (list == LIST_OPTIONAL_HAS || list == LIST_OPT_HAS)
        {
            row.m_Mode = AccessMode::EXISTS;
        }
        else if (list == LIST_ADD || list == LIST_REMOVE)
        {
            row.m_Mode = AccessMode::STRUCTURAL;  // recorded into the command buffer: ordered by the flush, never a race
        }
        else
        {
            row.m_Mode = AccessMode::NONE;  // Has, Without
        }
        if (list == LIST_WITHOUT)
        {
            row.m_Presence = Presence::EXCLUDED;
        }
        else if (list.rfind(OPT_PREFIX, 0) == 0 || list == LIST_ADD || list == LIST_REMOVE)
        {  // Opt*, Optional*, and Add / Remove (the entity may or may not have the component)
            row.m_Presence = Presence::OPTIONAL_PRESENCE;
        }
        table.m_Components.push_back(std::move(row));
    }
    return table;
}

std::vector<Diag> CheckAccess(const std::vector<SystemAccess>& systems)
{
    std::vector<Diag> diags;
    auto add = [&diags](Severity severity, const char* code, const SystemAccess& at, std::string message)
    {
        diags.push_back(
            { .m_Severity = severity, .m_Code = code, .m_Path = at.m_File, .m_Line = at.m_Line, .m_Message = std::move(message) }
        );
    };

    // Ordering edges (a runs before b), searched transitively by name.
    std::map<std::string, std::set<std::string>> successors;
    for (const SystemAccess& system : systems)
    {
        for (const std::string& after : system.m_After)
        {
            successors[ResolveOrderName(systems, after)].insert(system.m_Name);
        }
        for (const std::string& before : system.m_Before)
        {
            successors[system.m_Name].insert(ResolveOrderName(systems, before));
        }
    }
    auto isOrdered = [&successors](const std::string& from, const std::string& to)
    {
        std::set<std::string> seen;
        std::vector<std::string> stack{ from };
        while (!stack.empty())
        {
            const std::string current = stack.back();
            stack.pop_back();
            auto found = successors.find(current);
            if (found == successors.end())
            {
                continue;
            }
            for (const std::string& next : found->second)
            {
                if (next == to)
                {
                    return true;
                }
                if (seen.insert(next).second)
                {
                    stack.push_back(next);
                }
            }
        }
        return false;
    };

    // Per system: PL0003, PL0002, PL0101.
    for (const SystemAccess& system : systems)
    {
        for (const AccessComponent& component : system.m_Components)
        {
            if (component.m_IsUnknown)
            {
                add(Severity::ERR, "PL0003", system,
                    "system " + Where(system) + " names component '" + component.m_Name +
                        "' which is not a component of this target (a typo, or a header missing from HEADERS)");
            }
            if (component.m_Presence == Presence::EXCLUDED && FindWriter(system, component.m_Name) != nullptr)
            {
                add(Severity::ERR, "PL0002", system,
                    "system " + Where(system) + " writes component '" + component.m_Name +
                        "' and also lists it in Without: the query can never match");
            }
            if (component.m_Mode == AccessMode::READ && FindWriter(system, component.m_Name) != nullptr)
            {
                add(Severity::WARNING, "PL0101", system,
                    "system " + Where(system) + " lists component '" + component.m_Name +
                        "' in Read and Write: Write already allows reading");
            }
        }
    }

    // Per pair: PL0001 (components and singletons), PL0004.
    for (size_t i = 0; i < systems.size(); ++i)
    {
        for (size_t j = i + 1; j < systems.size(); ++j)
        {
            const SystemAccess& a = systems[i];
            const SystemAccess& b = systems[j];
            const bool isSameStage = a.m_Stage == b.m_Stage;
            const bool isOrderedPair = isOrdered(a.m_Name, b.m_Name) || isOrdered(b.m_Name, a.m_Name);
            // Different text is not always a different stage: the schedule gives a system without .Stage the last stage defined
            // so far, and a constant (STAGE_UPDATE) may hold the text another system wrote as a string.
            const bool isStageComparable = a.m_Stage.empty() == b.m_Stage.empty() && a.m_IsStageConstant == b.m_IsStageConstant;
            if (!isOrderedPair && (isSameStage || !isStageComparable) && CanOverlap(a, b))
            {
                std::set<std::string> reported;
                for (const AccessComponent& component : a.m_Components)
                {
                    if ((component.m_Mode != AccessMode::WRITE && component.m_Mode != AccessMode::READ) ||
                        !reported.insert(component.m_Name).second)
                    {
                        continue;
                    }
                    const std::string& name = component.m_Name;
                    const bool aWrites = HasMode(a, name, AccessMode::WRITE);
                    const bool aReads = HasMode(a, name, AccessMode::READ);
                    const bool bWrites = HasMode(b, name, AccessMode::WRITE);
                    const bool bReads = HasMode(b, name, AccessMode::READ);
                    const bool isWriteWrite = aWrites && bWrites;
                    const bool isReadWrite = !isWriteWrite && ((aWrites && bReads) || (aReads && bWrites));
                    if (!isWriteWrite && !isReadWrite)
                    {
                        continue;  // read next to read, or nothing shared
                    }
                    if (!isSameStage)
                    {
                        add(Severity::WARNING, "PL0006", b,
                            "systems " + Where(a) + " (stage " + StageText(a) + ") and " + Where(b) + " (stage " + StageText(b) +
                                ") " + (isWriteWrite ? "both write" : "write and read") + " component '" + name +
                                "' with no order between them, and metagen cannot tell whether the stages are the same one (a constant "
                                "against a string, or a system without .Stage): spell both stages alike, or add .After or .Before");
                    }
                    else if (isWriteWrite)
                    {
                        add(Severity::ERR, "PL0001", b,
                            "systems " + Where(a) + " and " + Where(b) + " both write component '" + name + "' in stage '" +
                                StageText(a) + "' with no order between them: add .After or .Before to one of them");
                    }
                    else
                    {
                        const SystemAccess& writer = aWrites ? a : b;
                        const SystemAccess& reader = aWrites ? b : a;
                        add(Severity::WARNING, "PL0005", b,
                            "system " + Where(writer) + " writes component '" + name + "' that " + Where(reader) + " reads in stage '" +
                                StageText(a) + "' with no order between them: the schedule runs them in registration order, so moving a "
                                "registration line changes the result; add .After or .Before to say which comes first");
                    }
                }
            }
            for (const AccessSingleton& x : a.m_Singletons)
            {
                for (const AccessSingleton& y : b.m_Singletons)
                {
                    if (x.m_Name != y.m_Name || !x.m_IsWrite || !y.m_IsWrite)
                    {
                        continue;
                    }
                    if (!isSameStage)
                    {
                        add(Severity::WARNING, "PL0004", b,
                            "singleton '" + x.m_Name + "' is written by " + Where(a) + " in stage '" + StageText(a) + "' and by " +
                                Where(b) + " in stage '" + StageText(b) + "': stages run in order, so this is legal; check that the later stage expects the earlier one's writes");
                    }
                    else if (!isOrderedPair)
                    {
                        add(Severity::ERR, "PL0001", b,
                            "systems " + Where(a) + " and " + Where(b) + " both write singleton '" + x.m_Name +
                                "' with no order between them: add .After or .Before to one of them");
                    }
                }
            }
        }
    }
    return diags;
}
}  // namespace metagen
