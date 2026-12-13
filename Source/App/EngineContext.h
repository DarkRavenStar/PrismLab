// Source/App/EngineContext.h
// EngineContext: the services the application creates once and hands down to every system (no process globals).
// Non-owning pointers: the creator (editor host, CLI main, a test) keeps every target alive longer than the context.
// Forward declarations only, so including this header links nothing. Docs/ARCHITECTURE.md lists which layer reads what.

#pragma once

namespace jobs
{
	struct JobSystem;
} // namespace jobs

namespace reflect
{
	struct Registry;
} // namespace reflect

namespace core
{
	struct MemoryContext;
} // namespace core

namespace app
{
	struct EngineContext
	{
		jobs::JobSystem* m_Jobs = nullptr; // shared worker pool; never null in the editor
		// immutable after startup; null in tests without reflection
		const reflect::Registry* m_Registry = nullptr;
		// persistent heap and per-thread scratch arenas; null = heap only
		const core::MemoryContext* m_Memory = nullptr;
	};
} // namespace app
