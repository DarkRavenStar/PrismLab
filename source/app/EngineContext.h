// source/app/EngineContext.h
// EngineContext: what the application owns once and hands down to every system (no process globals).
// Paradigm: DOD. A plain record of non-owning pointers; the application (editor main, CLI main, a test) creates the
// JobSystem and the reflection Registry, keeps them alive, and passes this struct (or a narrower per-system context
// built from it) to the code that needs them. Forward declarations only: including this header links nothing.
// Who builds it: source/editor/main.cpp. Who reads it: editor::Workspace and, package by package, the render, asset and
// material systems (docs/ARCHITECTURE.md in the repository lists which layer takes which part).
#pragma once

namespace jobs
{
struct JobSystem;
}  // namespace jobs

namespace reflect
{
struct Registry;
}  // namespace reflect

namespace core
{
struct MemoryContext;
}  // namespace core

namespace app
{
struct EngineContext
{
    jobs::JobSystem* m_Jobs = nullptr;              // shared worker pool; never null in the editor
    const reflect::Registry* m_Registry = nullptr;  // finalized; null when the caller has no registry (some tests)
    const core::MemoryContext* m_Memory = nullptr;  // persistent heap and per-thread scratch arenas; null = heap only
};
}  // namespace app
