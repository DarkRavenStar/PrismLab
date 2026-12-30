// Source/Jobs/Tests/WakeModelTests.cpp
// The futex wake handshake of JobSystem.cpp as a small model, checked over every interleaving of its steps.
//
// Steps modelled:
//   - Submitter side: WakeAfterPush and WakeOneSleeper.
//   - Worker side: WaitForWork and WakeAnotherWorker.
//
// State:
//   - One job cell per submitter (the per-thread queues), the sleeper count, the wake-pending flag and the wake epoch.
//   - A futex wait returns at once when the epoch differs from the value read before, else blocks until a notify picks it.
//
// The property:
//   - No run ends with a job still queued and every worker asleep or finished (a lost wake-up).
//
// Two memory models:
//   - sequential consistency: every step acts on the shared memory at once.
//   - TSO (x86): a plain store waits in the thread's store buffer until it is committed at some later step.
//     A fence, a read-modify-write and a futex call commit the buffer first.
//     A load sees the newest entry of its own buffer.
//
// Not covered:
//   - The weaker orders of ARM (Android) and the C++ abstract machine.
//   - A model checker on the C11 copy in Tests/Model/WakeHandshake.c (GenMC) covers those.
//
// Mutations prove the check is not vacuous: each removes one step the protocol relies on and must be found.

#include <string>
#include <unordered_set>
#include <vector>

#include "doctest/doctest.h"

#include "Core/BasicTypes.h"

namespace
{
	constexpr u32 MAXIMUM_JOB_CELLS = 3;
	constexpr u32 MAXIMUM_THREADS = 5;
	constexpr u32 REGISTER_COUNT = 4;
	constexpr u32 BUFFER_CAPACITY = 4;
	constexpr u32 STATE_LIMIT = 4000000; // a run that needs more states is reported, not left running

	// Shared variables: one job cell per submitter, then the three words of the handshake.
	constexpr u8 VARIABLE_SLEEPERS = MAXIMUM_JOB_CELLS;
	constexpr u8 VARIABLE_PENDING = MAXIMUM_JOB_CELLS + 1;
	constexpr u8 VARIABLE_EPOCH = MAXIMUM_JOB_CELLS + 2;
	constexpr u32 VARIABLE_COUNT = MAXIMUM_JOB_CELLS + 3;

	// Registers: r0 the value a step tests, r1 the old value of a read-modify-write, r3 the epoch a sleeper read.
	constexpr u8 REGISTER_TESTED = 0;
	constexpr u8 REGISTER_OLD = 1;
	constexpr u8 REGISTER_EPOCH = 3;

	enum class Operation : u8
	{
		STORE,
		LOAD,
		FETCH_ADD,
		EXCHANGE,
		COMPARE_EXCHANGE,
		FENCE,
		FUTEX_WAIT,
		FUTEX_WAKE_ONE,
		BRANCH_IF_ZERO,
		BRANCH_IF_NOT_ZERO,
		JUMP,
		TAKE_JOB,
		EXIT_IF_ALL_DONE,
		END,
	};

	struct Instruction
	{
		Operation m_Operation = Operation::END;
		u8 m_Variable = 0;
		u8 m_Register = 0;
		u8 m_Value = 0; // the immediate, or the expected value of COMPARE_EXCHANGE
		u8 m_Desired = 0; // COMPARE_EXCHANGE
		u32 m_Target = 0; // branch and jump target
	};

	using Program = std::vector<Instruction>;

	struct ModelOptions
	{
		bool m_IsTotalStoreOrder = false;
		u32 m_JobCount = 2; // one submitter and one job cell per job
		u32 m_WorkerCount = 1;
		bool m_HasSubmitterFence = true; // the fence between the push and the sleeper count read (WakeAfterPush)
		bool m_HasSleeperFence = true; // the fence between the epoch read and the queue check (WaitForWork)
		bool m_ChecksQueueBeforeWaiting = true; // HasQueuedJobs after the fence
		bool m_ClearsPendingWhenSleeping = true; // m_IsWakePending.store(false) when going to sleep
		// clears m_IsWakePending before the epoch read instead of after it (the ordering the protocol must not use)
		bool m_ClearsPendingBeforeEpochRead = false;
	};

	struct ThreadState
	{
		u8 m_ProgramCounter = 0;
		bool m_IsBlocked = false;
		bool m_IsDone = false;
		u8 m_WaitVariable = 0;
		u8 m_WaitValue = 0;
		u8 m_Registers[REGISTER_COUNT] = {};
		u8 m_BufferCount = 0;
		u8 m_BufferVariable[BUFFER_CAPACITY] = {};
		u8 m_BufferValue[BUFFER_CAPACITY] = {};
	};

	struct State
	{
		u8 m_Memory[VARIABLE_COUNT] = {};
		u8 m_ConsumedCount = 0; // jobs taken; not part of the memory, a harness counter
		ThreadState m_Threads[MAXIMUM_THREADS];
	};

	struct ModelResult
	{
		u64 m_StateCount = 0;
		bool m_IsLimitHit = false;
		bool m_HasLostWakeUp = false;
		std::string m_Description; // the first stuck state found
	};

	// ---- Programs ---------------------------------------------------------------------------------------------------

	void Emit(Program& program, Operation operation, u8 variable, u8 registerIndex, u8 value, u32 target)
	{
		program.push_back(Instruction{ operation, variable, registerIndex, value, 0, target });
	}

	// WakeOneSleeper: nothing to do when a notification is in flight, else raise the flag, bump the epoch, wake one waiter.
	// Six instructions; the two branches jump over the rest.
	void EmitWakeOne(Program& program)
	{
		const u32 after = static_cast<u32>(program.size()) + 6;
		Emit(program, Operation::LOAD, VARIABLE_PENDING, REGISTER_OLD, 0, 0);
		Emit(program, Operation::BRANCH_IF_NOT_ZERO, 0, REGISTER_OLD, 0, after);
		Emit(program, Operation::EXCHANGE, VARIABLE_PENDING, REGISTER_OLD, 1, 0);
		Emit(program, Operation::BRANCH_IF_NOT_ZERO, 0, REGISTER_OLD, 0, after);
		Emit(program, Operation::FETCH_ADD, VARIABLE_EPOCH, REGISTER_OLD, 1, 0);
		Emit(program, Operation::FUTEX_WAKE_ONE, VARIABLE_EPOCH, 0, 0, 0);
	}

	// WakeAfterPush for the job of one submitter.
	Program BuildSubmitter(u32 cell, const ModelOptions& options)
	{
		Program program;
		Emit(program, Operation::STORE, static_cast<u8>(cell), 0, 1, 0);

		if (options.m_HasSubmitterFence)
		{
			Emit(program, Operation::FENCE, 0, 0, 0, 0);
		}

		Emit(program, Operation::LOAD, VARIABLE_SLEEPERS, REGISTER_TESTED, 0, 0);
		const u32 branch = static_cast<u32>(program.size());
		Emit(program, Operation::BRANCH_IF_ZERO, 0, REGISTER_TESTED, 0, 0);
		EmitWakeOne(program);
		program[branch].m_Target = static_cast<u32>(program.size());
		Emit(program, Operation::END, 0, 0, 0, 0);

		return program;
	}

	// Takes a job from one cell with a compare-exchange; jumps to `top` after a taken job. Six instructions.
	void EmitTryTake(Program& program, u32 cell, u32 top)
	{
		const u32 next = static_cast<u32>(program.size()) + 6;
		Emit(program, Operation::LOAD, static_cast<u8>(cell), REGISTER_TESTED, 0, 0);
		Emit(program, Operation::BRANCH_IF_ZERO, 0, REGISTER_TESTED, 0, next);
		program.push_back(Instruction{ Operation::COMPARE_EXCHANGE, static_cast<u8>(cell), REGISTER_TESTED, 1, 0, 0 });
		Emit(program, Operation::BRANCH_IF_ZERO, 0, REGISTER_TESTED, 0, next);
		Emit(program, Operation::TAKE_JOB, 0, 0, 0, 0);
		Emit(program, Operation::JUMP, 0, 0, 0, top);
	}

	// HasQueuedJobs: jumps to the patched target when any cell holds a job; the branch indices are returned for patching.
	std::vector<u32> EmitHasQueuedJobs(Program& program, u32 jobCount)
	{
		std::vector<u32> branches;

		for (u32 cell = 0; cell < jobCount; ++cell)
		{
			Emit(program, Operation::LOAD, static_cast<u8>(cell), REGISTER_TESTED, 0, 0);
			branches.push_back(static_cast<u32>(program.size()));
			Emit(program, Operation::BRANCH_IF_NOT_ZERO, 0, REGISTER_TESTED, 0, 0);
		}

		return branches;
	}

	void Patch(Program& program, const std::vector<u32>& branches, u32 target)
	{
		for (const u32 branch : branches)
		{
			program[branch].m_Target = target;
		}
	}

	// WaitForWork without the idle polling: raise the sleeper count, read the epoch, clear the flag, fence, re-check the
	// queues, then wait on the epoch (skipped when a job is queued).
	void EmitSleep(Program& program, const ModelOptions& options)
	{
		Emit(program, Operation::FETCH_ADD, VARIABLE_SLEEPERS, REGISTER_OLD, 1, 0);

		const bool isClearBeforeRead = options.m_ClearsPendingWhenSleeping && options.m_ClearsPendingBeforeEpochRead;
		const bool isClearAfterRead = options.m_ClearsPendingWhenSleeping && !options.m_ClearsPendingBeforeEpochRead;

		if (isClearBeforeRead)
		{
			Emit(program, Operation::STORE, VARIABLE_PENDING, 0, 0, 0);
		}

		Emit(program, Operation::LOAD, VARIABLE_EPOCH, REGISTER_EPOCH, 0, 0);

		if (isClearAfterRead)
		{
			Emit(program, Operation::STORE, VARIABLE_PENDING, 0, 0, 0);
		}

		if (options.m_HasSleeperFence)
		{
			Emit(program, Operation::FENCE, 0, 0, 0, 0);
		}

		std::vector<u32> hasJob;

		if (options.m_ChecksQueueBeforeWaiting)
		{
			hasJob = EmitHasQueuedJobs(program, options.m_JobCount);
		}

		Emit(program, Operation::FUTEX_WAIT, VARIABLE_EPOCH, REGISTER_EPOCH, 0, 0);
		Patch(program, hasJob, static_cast<u32>(program.size()));
		Emit(program, Operation::FETCH_ADD, VARIABLE_SLEEPERS, REGISTER_OLD, 0xFF, 0); // minus one
		Emit(program, Operation::STORE, VARIABLE_PENDING, 0, 0, 0);
	}

	// WakeAnotherWorker, then back to the top of the worker loop (instruction 0).
	void EmitChainedWake(Program& program, const ModelOptions& options)
	{
		const std::vector<u32> hasJob = EmitHasQueuedJobs(program, options.m_JobCount);
		Emit(program, Operation::JUMP, 0, 0, 0, 0);
		Patch(program, hasJob, static_cast<u32>(program.size()));
		Emit(program, Operation::LOAD, VARIABLE_SLEEPERS, REGISTER_TESTED, 0, 0);
		Emit(program, Operation::BRANCH_IF_ZERO, 0, REGISTER_TESTED, 0, 0);
		EmitWakeOne(program);
		Emit(program, Operation::JUMP, 0, 0, 0, 0);
	}

	Program BuildWorker(const ModelOptions& options)
	{
		Program program;
		Emit(program, Operation::EXIT_IF_ALL_DONE, 0, 0, 0, 0);

		for (u32 cell = 0; cell < options.m_JobCount; ++cell)
		{
			EmitTryTake(program, cell, 0);
		}

		EmitSleep(program, options);
		EmitChainedWake(program, options);

		return program;
	}

	// ---- Steps ------------------------------------------------------------------------------------------------------

	u8 ReadVariable(const State& state, u32 thread, u8 variable)
	{
		const ThreadState& self = state.m_Threads[thread];

		for (u32 entry = self.m_BufferCount; entry > 0; --entry)
		{
			if (self.m_BufferVariable[entry - 1] == variable)
			{
				return self.m_BufferValue[entry - 1];
			}
		}

		return state.m_Memory[variable];
	}

	void CommitOldest(State& state, u32 thread)
	{
		ThreadState& self = state.m_Threads[thread];
		state.m_Memory[self.m_BufferVariable[0]] = self.m_BufferValue[0];

		for (u32 entry = 1; entry < self.m_BufferCount; ++entry)
		{
			self.m_BufferVariable[entry - 1] = self.m_BufferVariable[entry];
			self.m_BufferValue[entry - 1] = self.m_BufferValue[entry];
		}

		--self.m_BufferCount;
	}

	void Drain(State& state, u32 thread)
	{
		while (state.m_Threads[thread].m_BufferCount != 0)
		{
			CommitOldest(state, thread);
		}
	}

	void WriteVariable(State& state, u32 thread, u8 variable, u8 value, bool isTotalStoreOrder)
	{
		if (!isTotalStoreOrder)
		{
			state.m_Memory[variable] = value;

			return;
		}

		ThreadState& self = state.m_Threads[thread];

		if (self.m_BufferCount == BUFFER_CAPACITY)
		{
			CommitOldest(state, thread);
		}

		self.m_BufferVariable[self.m_BufferCount] = variable;
		self.m_BufferValue[self.m_BufferCount] = value;
		++self.m_BufferCount;
	}

	// A read-modify-write acts on the memory in one step after the thread's buffer is committed (a locked instruction on x86).
	u8 ReadModifyWrite(State& state, u32 thread, u8 variable, u8 newValue)
	{
		Drain(state, thread);
		const u8 old = state.m_Memory[variable];
		state.m_Memory[variable] = newValue;

		return old;
	}

	void StepMemory(State& state, u32 thread, const Instruction& instruction, const ModelOptions& options)
	{
		u8& destination = state.m_Threads[thread].m_Registers[instruction.m_Register % REGISTER_COUNT];
		const u8 variable = instruction.m_Variable;

		switch (instruction.m_Operation)
		{
			case Operation::STORE:
				WriteVariable(state, thread, variable, instruction.m_Value, options.m_IsTotalStoreOrder);
				break;
			case Operation::LOAD: destination = ReadVariable(state, thread, variable); break;
			case Operation::FETCH_ADD:
				Drain(state, thread);
				destination =
					ReadModifyWrite(state, thread, variable, static_cast<u8>(state.m_Memory[variable] + instruction.m_Value));

				break;
			case Operation::EXCHANGE: destination = ReadModifyWrite(state, thread, variable, instruction.m_Value); break;
			case Operation::COMPARE_EXCHANGE:
				Drain(state, thread);
				destination = state.m_Memory[variable] == instruction.m_Value ? 1 : 0;
				state.m_Memory[variable] = destination != 0 ? instruction.m_Desired : state.m_Memory[variable];
				break;
			default:
				Drain(state, thread); // FENCE
				break;
		}
	}

	bool IsMemoryOperation(Operation operation)
	{
		return operation == Operation::STORE ||
			operation == Operation::LOAD ||
			operation == Operation::FETCH_ADD ||
			operation == Operation::EXCHANGE ||
			operation == Operation::COMPARE_EXCHANGE ||
			operation == Operation::FENCE;
	}

	bool IsBranchOperation(Operation operation)
	{
		return operation == Operation::BRANCH_IF_ZERO ||
			operation == Operation::BRANCH_IF_NOT_ZERO ||
			operation == Operation::JUMP;
	}

	void StepBranch(ThreadState& self, const Instruction& instruction)
	{
		const bool isZero = self.m_Registers[instruction.m_Register % REGISTER_COUNT] == 0;
		const bool shouldJump = instruction.m_Operation == Operation::JUMP ||
			(instruction.m_Operation == Operation::BRANCH_IF_ZERO && isZero) ||
			(instruction.m_Operation == Operation::BRANCH_IF_NOT_ZERO && !isZero);

		self.m_ProgramCounter = shouldJump ? static_cast<u8>(instruction.m_Target) : static_cast<u8>(self.m_ProgramCounter + 1);
	}

	// FUTEX_WAIT: commit the buffer (a system call), then return at once when the epoch differs, else block on the same
	// instruction (so a woken thread looks at the epoch again, as std::atomic::wait does).
	void StepFutexWait(State& state, u32 thread, const Instruction& instruction)
	{
		Drain(state, thread);
		ThreadState& self = state.m_Threads[thread];
		const u8 expected = self.m_Registers[instruction.m_Register % REGISTER_COUNT];

		if (state.m_Memory[instruction.m_Variable] != expected)
		{
			++self.m_ProgramCounter;

			return;
		}

		self.m_IsBlocked = true;
		self.m_WaitVariable = instruction.m_Variable;
		self.m_WaitValue = expected;
	}

	// FUTEX_WAKE_ONE: the notify wakes any one blocked waiter, so every choice is a successor; none blocked, one successor.
	void WakeOneWaiter(const State& state, u32 variable, std::vector<State>& out)
	{
		const size_t firstNew = out.size();

		for (u32 other = 0; other < MAXIMUM_THREADS; ++other)
		{
			const ThreadState& waiter = state.m_Threads[other];
			const bool isWaiting = waiter.m_IsBlocked && waiter.m_WaitVariable == variable;

			if (!isWaiting)
			{
				continue;
			}

			State woken = state;
			woken.m_Threads[other].m_IsBlocked = false;
			out.push_back(woken);
		}

		if (out.size() == firstNew)
		{
			out.push_back(state);
		}
	}

	// The successors of one step of one thread.
	void StepThread
	(
		const State& before,
		u32 thread,
		const Program& program,
		const ModelOptions& options,
		std::vector<State>& out
	)
	{
		State state = before;
		ThreadState& self = state.m_Threads[thread];
		const Instruction& instruction = program[self.m_ProgramCounter];
		const Operation operation = instruction.m_Operation;

		if (IsMemoryOperation(operation))
		{
			StepMemory(state, thread, instruction, options);
			++self.m_ProgramCounter;
		}

		if (operation == Operation::FUTEX_WAIT)
		{
			StepFutexWait(state, thread, instruction);
		}

		if (operation == Operation::FUTEX_WAKE_ONE)
		{
			Drain(state, thread);
			++self.m_ProgramCounter;
			WakeOneWaiter(state, instruction.m_Variable, out);

			return;
		}

		if (operation == Operation::TAKE_JOB)
		{
			++state.m_ConsumedCount;
			++self.m_ProgramCounter;
		}

		if (operation == Operation::EXIT_IF_ALL_DONE)
		{
			self.m_IsDone = state.m_ConsumedCount == options.m_JobCount;
			++self.m_ProgramCounter;
		}

		if (operation == Operation::END)
		{
			self.m_IsDone = true;
		}

		if (IsBranchOperation(operation))
		{
			StepBranch(self, instruction);
		}

		out.push_back(state);
	}

	// ---- Search -----------------------------------------------------------------------------------------------------

	struct StateKey
	{
		u64 m_First = 0;
		u64 m_Second = 0;

		bool operator==(const StateKey& other) const
		{
			return m_First == other.m_First && m_Second == other.m_Second;
		}
	};

	struct StateKeyHash
	{
		size_t operator()(const StateKey& key) const
		{
			return static_cast<size_t>(key.m_First);
		}
	};

	// Two independent FNV-1a hashes over every field that matters: a state is dropped as seen only when both agree, so a
	// collision (about 1 in 10^20 for a million states) would hide a state, not report a false one.
	StateKey KeyOf(const State& state, u32 threadCount)
	{
		constexpr u64 FIRST_BASIS = 14695981039346656037ull;
		constexpr u64 SECOND_BASIS = 0x9E3779B97F4A7C15ull;
		constexpr u64 FIRST_PRIME = 1099511628211ull;
		constexpr u64 SECOND_PRIME = 0x100000001B3ull * 2 + 1;
		StateKey key{ FIRST_BASIS, SECOND_BASIS };
		const auto add = [&key](u8 value)
		{
			key.m_First = (key.m_First ^ value) * FIRST_PRIME;
			key.m_Second = (key.m_Second + value + 1) * SECOND_PRIME;
			key.m_Second ^= key.m_Second >> 29;
		};

		for (const u8 value : state.m_Memory)
		{
			add(value);
		}

		add(state.m_ConsumedCount);

		for (u32 thread = 0; thread < threadCount; ++thread)
		{
			const ThreadState& self = state.m_Threads[thread];
			add(self.m_ProgramCounter);
			add(static_cast<u8>((self.m_IsBlocked ? 1 : 0) | (self.m_IsDone ? 2 : 0)));
			add(self.m_WaitVariable);
			add(self.m_WaitValue);

			for (const u8 value : self.m_Registers)
			{
				add(value);
			}

			add(self.m_BufferCount);

			for (u32 entry = 0; entry < self.m_BufferCount; ++entry)
			{
				add(self.m_BufferVariable[entry]);
				add(self.m_BufferValue[entry]);
			}
		}

		return key;
	}

	// Every enabled transition: a step of each thread that is neither done nor blocked, and the commit of the oldest entry of
	// each non-empty store buffer.
	void Successors
	(
		const State& state,
		const std::vector<Program>& programs,
		const ModelOptions& options,
		std::vector<State>& out
	)
	{
		for (u32 thread = 0; thread < programs.size(); ++thread)
		{
			const ThreadState& self = state.m_Threads[thread];

			if (!self.m_IsDone && !self.m_IsBlocked)
			{
				StepThread(state, thread, programs[thread], options, out);
			}

			if (self.m_BufferCount != 0)
			{
				State committed = state;
				CommitOldest(committed, thread);
				out.push_back(committed);
			}
		}
	}

	std::string Describe(const State& state, u32 threadCount)
	{
		std::string text = "memory";

		for (const u8 value : state.m_Memory)
		{
			text += " " + std::to_string(value);
		}

		text += ", consumed " + std::to_string(state.m_ConsumedCount) + ", threads";

		for (u32 thread = 0; thread < threadCount; ++thread)
		{
			const ThreadState& self = state.m_Threads[thread];
			text += " [pc " + std::to_string(self.m_ProgramCounter) + (self.m_IsBlocked ? " blocked" : "") +
				(self.m_IsDone ? " done" : "") + "]";
		}

		return text;
	}

	std::vector<Program> BuildPrograms(const ModelOptions& options)
	{
		std::vector<Program> programs;

		for (u32 cell = 0; cell < options.m_JobCount; ++cell)
		{
			programs.push_back(BuildSubmitter(cell, options));
		}

		for (u32 worker = 0; worker < options.m_WorkerCount; ++worker)
		{
			programs.push_back(BuildWorker(options));
		}

		return programs;
	}

	// Depth-first search over the reachable states. A state with no enabled transition that has not taken every job is a
	// lost wake-up: every worker sleeps or has left while a job waits.
	ModelResult RunModel(const ModelOptions& options)
	{
		const std::vector<Program> programs = BuildPrograms(options);
		const u32 threadCount = static_cast<u32>(programs.size());
		ModelResult result;
		std::unordered_set<StateKey, StateKeyHash> seen;
		std::vector<State> stack{ State{} };
		std::vector<State> successors;
		seen.insert(KeyOf(stack.back(), threadCount));

		while (!stack.empty() && !result.m_HasLostWakeUp && !result.m_IsLimitHit)
		{
			const State state = stack.back();
			stack.pop_back();
			successors.clear();
			Successors(state, programs, options, successors);
			result.m_HasLostWakeUp = successors.empty() && state.m_ConsumedCount != options.m_JobCount;

			if (result.m_HasLostWakeUp)
			{
				result.m_Description = Describe(state, threadCount);
			}

			for (const State& next : successors)
			{
				if (seen.insert(KeyOf(next, threadCount)).second)
				{
					stack.push_back(next);
				}
			}

			result.m_IsLimitHit = seen.size() > STATE_LIMIT;
		}

		result.m_StateCount = seen.size();

		return result;
	}

	ModelOptions Options(bool isTotalStoreOrder, u32 jobCount, u32 workerCount)
	{
		ModelOptions options;
		options.m_IsTotalStoreOrder = isTotalStoreOrder;
		options.m_JobCount = jobCount;
		options.m_WorkerCount = workerCount;

		return options;
	}
} // namespace

TEST_CASE("TheWakeHandshakeLosesNoJobUnderSequentialConsistency")
{
	for (const u32 workerCount : { 1u, 2u })
	{
		const u32 jobCount = 3 - workerCount; // 2 jobs with 1 worker, 1 job with 2 workers: both fit the state limit
		const ModelResult result = RunModel(Options(false, jobCount, workerCount));
		INFO("workers ", workerCount, ": ", result.m_Description);
		CHECK_FALSE(result.m_IsLimitHit);
		CHECK_FALSE(result.m_HasLostWakeUp);
		CHECK(result.m_StateCount > 1000); // the search really walked the interleavings
	}
}

TEST_CASE("TheWakeHandshakeLosesNoJobUnderTotalStoreOrder")
{
	for (const u32 workerCount : { 1u, 2u })
	{
		const u32 jobCount = 3 - workerCount;
		const ModelResult result = RunModel(Options(true, jobCount, workerCount));
		INFO("workers ", workerCount, ": ", result.m_Description);
		CHECK_FALSE(result.m_IsLimitHit);
		CHECK_FALSE(result.m_HasLostWakeUp);
		CHECK(result.m_StateCount > 1000);
	}
}

// Each mutation removes a step the handshake relies on. If the search did not find the loss, it would prove nothing.
TEST_CASE("TheWakeHandshakeSearchFindsALossWhenTheQueueCheckBeforeWaitingIsRemoved")
{
	ModelOptions options = Options(false, 2, 1);
	options.m_ChecksQueueBeforeWaiting = false;
	const ModelResult result = RunModel(options);
	CHECK(result.m_HasLostWakeUp);
}

TEST_CASE("TheWakeHandshakeSearchFindsALossWhenTheSubmitterFenceIsRemovedUnderTotalStoreOrder")
{
	ModelOptions options = Options(true, 2, 1);
	options.m_HasSubmitterFence = false;
	const ModelResult result = RunModel(options);
	CHECK(result.m_HasLostWakeUp);

	// the same program is safe under sequential consistency: the fence is what the store buffer needs
	options.m_IsTotalStoreOrder = false;
	CHECK_FALSE(RunModel(options).m_HasLostWakeUp);
}

TEST_CASE("TheWakeHandshakeSearchFindsALossWhenTheSleeperDoesNotClearTheWakeFlag")
{
	ModelOptions options = Options(false, 2, 1);
	options.m_ClearsPendingWhenSleeping = false;
	const ModelResult result = RunModel(options);
	CHECK(result.m_HasLostWakeUp);
}

// The flag is cleared after the epoch read and the clear is a plain store, so the sleeper's fence is what commits
// it before the queue check (the locked add that raises the sleeper count comes before the clear and no longer does it).
TEST_CASE("TheSleeperFenceIsNeededUnderTotalStoreOrderBecauseTheFlagClearIsAPlainStore")
{
	ModelOptions options = Options(true, 2, 1);
	options.m_HasSleeperFence = false;
	CHECK(RunModel(options).m_HasLostWakeUp);
}

// A broken variant: the flag is cleared before the epoch read. A submitter delayed between its push and
// its wake-up sets the flag after the clear and bumps the epoch before the read, after the worker took its job; the
// worker waits on that epoch and the next submit sees the stale flag and wakes nobody.
TEST_CASE("TheWakeHandshakeLosesAJobWhenTheFlagIsClearedBeforeTheEpochRead")
{
	ModelOptions options = Options(false, 2, 1);
	options.m_ClearsPendingBeforeEpochRead = true;
	const ModelResult result = RunModel(options);
	INFO(result.m_Description);
	CHECK(result.m_HasLostWakeUp);

	options.m_IsTotalStoreOrder = true;
	CHECK(RunModel(options).m_HasLostWakeUp);
}
