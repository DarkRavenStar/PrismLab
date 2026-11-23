// tools/metagen/src/AccessCheck.h
// The access table of a system and the checks across systems, whatever syntax filled the table.
// A system's access is a plain table: component rows (name, id, mode, presence) and singleton rows (name, id, write). The
// declaration style only decides how a table is filled; the checks depend on the table alone. Two styles fill it today:
// the lists of an `.AccessStruct = true` system (.Read / .Write / .Without / ...), and the `entities::Access<...>` types of the
// parameters of every other system (Entity, Query, ArchetypeView, ChunkColumns, WorldView, and the `R&` singleton parameters).
// CHECKS (CheckAccess), all reported as compiler-format diagnostics (Diagnostics.h):
//   PL0001  two systems of one stage write one component or singleton with no ordering (.After / .Before, transitive) and
//           queries that can overlap (they are disjoint only when one requires a component the other excludes);
//   PL0002  one system writes a component and excludes it with Without;
//   PL0003  a component name that is not among the target's components (only when the set of components is known);
//   PL0004  (warning) one singleton written in two different stages (legal: stages run in order; the scene's hierarchy singletons do it on purpose);
//   PL0005  (warning) one system writes a component another system of the same stage reads, with no order between them: the
//           schedule runs them in registration order, so moving a registration line changes the result;
//   PL0006  (warning) two systems conflict on a component and nothing orders them, but their stages cannot be compared here (one
//           stage is a constant and the other a string, or only one of them has a .Stage): whether they share a stage is unknown;
//   PL0101  (warning) Read and Write of one component in one system.
// Stages are compared as written (the text of .Stage); a system with no .Stage has the empty stage, which differs from every
// named one (stages are ordered by the schedule, so different stages never race). The schedule puts a system without .Stage in
// the last stage defined so far, and a constant such as STAGE_UPDATE holds text this tool does not read, so those two cases are
// not provably different from a named stage: PL0006 says so instead of staying silent.
// Order names (.After / .Before) are resolved as the schedule does (Schedule::ResolveOrderName): the exact name, else the one
// system whose name contains the text; a text that matches none or several gives no edge here (the schedule reports it as a
// build error).
// CALLED BY: Driver.cpp (after every file is parsed), tests/TestMain.cpp.
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "Diagnostics.h"
#include "Metagen.h"

namespace metagen
{
// The same values as entities::AccessMode and entities::Presence (engine/entities/Access.h).
enum class AccessMode : uint8_t
{
    NONE,    // filter only (Has / Without)
    EXISTS,  // OptionalHas, OptHas
    READ,
    WRITE,
    STRUCTURAL,  // Add / Remove of a row system: staged into the command buffer, only the name is checked (PL0003)
};

enum class Presence : uint8_t
{
    REQUIRED,
    OPTIONAL_PRESENCE,  // entities::Presence::OPTIONAL; not OPTIONAL here because a Windows header defines that macro
    EXCLUDED,
};

struct AccessComponent
{
    std::string m_Name;  // qualified name when resolved, else as written
    uint32_t m_Id = 0;   // Fnv1a32 of m_Name
    AccessMode m_Mode = AccessMode::READ;
    Presence m_Presence = Presence::REQUIRED;
    bool m_IsUnknown = false;  // not among the known components (set only when the set was given)
};

struct AccessSingleton
{
    std::string m_Name;
    uint32_t m_Id = 0;
    bool m_IsWrite = false;
};

struct SystemAccess
{
    std::string m_Name;  // qualified, as the schedule knows it (.Name when given)
    std::string m_File;
    uint32_t m_Line = 0;
    std::string m_Stage;                // as written (quotes removed); empty = the default stage
    bool m_IsStageConstant = false;     // written as a name (STAGE_REPORT), not as a string: its text is not known here
    std::vector<std::string> m_After;   // names this system runs after
    std::vector<std::string> m_Before;  // names this system runs before
    std::vector<AccessComponent> m_Components;
    std::vector<AccessSingleton> m_Singletons;
};

// The access of one system as list entries ({ "Write", "PositionComponent" }): the lists of an access-struct system, or the
// entries read out of the `entities::Access<...>` text of its parameters plus its `R&` singleton parameters. A parameter whose
// type is an alias or a Definition written elsewhere gives no entries (the parser does not look inside it).
std::vector<SystemAccessEntry> AccessEntriesOf(const SystemDeclaration& system);

// What the checks need of one system, and nothing else: its names, order designators and access entries. The driver keeps
// these in its cache manifest, so a SYSTEMS file that did not change is not parsed again for the checks across files.
struct SystemFacts
{
    std::string m_Name;       // unqualified function name
    std::string m_Namespace;  // named namespaces only
    std::vector<Attribute> m_Designators;  // only .Name, .Stage, .After and .Before, as written
    std::vector<SystemAccessEntry> m_Entries;  // AccessEntriesOf the system
    uint32_t m_Line = 0;

    std::string QualifiedName() const
    {
        return m_Namespace.empty() ? m_Name : m_Namespace + "::" + m_Name;
    }
};

SystemFacts FactsOf(const SystemDeclaration& system);

// Fills a table from one system. `knownComponents` (qualified names) resolves each written name innermost namespace first
// and marks the unresolved as unknown; nullptr = not known, names are kept as written and never unknown.
SystemAccess BuildSystemAccess(
    const SystemDeclaration& system, const std::string& file, const std::set<std::string>* knownComponents
);
SystemAccess BuildSystemAccess(const SystemFacts& system, const std::string& file, const std::set<std::string>* knownComponents);

// The four checks and the warning over all systems of a target, in a stable order (by system, then check).
std::vector<Diag> CheckAccess(const std::vector<SystemAccess>& systems);
}  // namespace metagen
