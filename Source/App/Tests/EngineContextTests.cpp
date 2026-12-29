// Source/App/Tests/EngineContextTests.cpp
// app::EngineContext holds non-owning pointers to the services the application creates.
//
// The context:
//   - The services are the job system, the reflection registry and the memory context.
//   - It has no start-up or shutdown of its own.
//   - The application boots the services, fills the context, hands it down and clears it before the services go.
//
// What these cases check:
//   - They run that lifecycle with real services and check that the context stays a plain borrower.
//   - Defaults are empty.
//   - What is set arrives unchanged in every copy.
//   - Clearing it twice changes nothing and touches no service.

#include <string>
#include <utility>

#include "doctest/doctest.h"

#include "App/EngineContext.h"
#include "Core/MemoryContext.h"
#include "Jobs/JobSystem.h"
#include "Reflect/Registry.h"

namespace
{
	constexpr u32 TEST_WORKER_COUNT = 2;

	// What a system down the chain reads: the job system and the registry it was handed.
	struct Consumer
	{
		jobs::JobSystem* m_Jobs = nullptr;
		const reflect::Registry* m_Registry = nullptr;
		const core::MemoryContext* m_Memory = nullptr;

		explicit Consumer(const app::EngineContext& engine)
			: m_Jobs(engine.m_Jobs)
			, m_Registry(engine.m_Registry)
			, m_Memory(engine.m_Memory)
		{
		}
	};
} // namespace

TEST_CASE("EngineContext starts empty")
{
	const app::EngineContext engine;
	CHECK(engine.m_Jobs == nullptr);
	CHECK(engine.m_Registry == nullptr);
	CHECK(engine.m_Memory == nullptr);
}

TEST_CASE("EngineContext boot hands the services to the systems that read it")
{
	jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
	reflect::Registry registry = reflect::MakeRegistry();
	std::string errors;
	REQUIRE_MESSAGE(reflect::FinalizeRegistry(registry, &errors), errors);
	core::MemoryContext memory;

	app::EngineContext engine;
	engine.m_Jobs = &jobSystem;
	engine.m_Registry = &registry;
	engine.m_Memory = &memory;

	const Consumer consumer(engine);
	CHECK(consumer.m_Jobs == &jobSystem);
	CHECK(consumer.m_Registry == &registry);
	CHECK(consumer.m_Memory == &memory);
	CHECK(consumer.m_Jobs->m_WorkerThreadCount == TEST_WORKER_COUNT);
}

TEST_CASE("EngineContext copies share the services and leave the original alone")
{
	jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
	app::EngineContext engine;
	engine.m_Jobs = &jobSystem;

	app::EngineContext copy = engine;
	CHECK(copy.m_Jobs == &jobSystem);
	copy.m_Jobs = nullptr;
	// a copy that drops its pointer does not drop the original's
	CHECK(engine.m_Jobs == &jobSystem);

	CHECK(copy.m_Registry == nullptr);
}

TEST_CASE("EngineContext shutdown is idempotent and leaves the services alive")
{
	jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
	reflect::Registry registry = reflect::MakeRegistry();
	std::string errors;
	REQUIRE_MESSAGE(reflect::FinalizeRegistry(registry, &errors), errors);

	app::EngineContext engine;
	engine.m_Jobs = &jobSystem;
	engine.m_Registry = &registry;

	engine = {}; // the application's shutdown step, before the services are destroyed
	CHECK(engine.m_Jobs == nullptr);
	CHECK(engine.m_Registry == nullptr);
	CHECK(engine.m_Memory == nullptr);
	engine = {}; // a second shutdown changes nothing
	CHECK(engine.m_Jobs == nullptr);
	CHECK(engine.m_Registry == nullptr);

	// the context owns nothing: the job system is still running and is destroyed by its own scope
	CHECK(jobSystem.m_WorkerThreadCount == TEST_WORKER_COUNT);
	CHECK(jobSystem.m_QueueCount > 0);
}

TEST_CASE("EngineContext can be booted again after a shutdown")
{
	jobs::JobSystem first(TEST_WORKER_COUNT);
	app::EngineContext engine;
	engine.m_Jobs = &first;
	engine = {};

	jobs::JobSystem second(TEST_WORKER_COUNT);
	engine.m_Jobs = &second;
	CHECK(engine.m_Jobs == &second);
	CHECK(std::as_const(engine).m_Registry == nullptr);
}
