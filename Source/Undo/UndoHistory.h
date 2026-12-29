// Source/Undo/UndoHistory.h
// Guide: Docs/Learn/05-UndoTree.md
// Undo history as a tree of states, stored as plain tables.
//
// Tables:
//   - steps (the states), changes (what each step changed) and one byte arena (the old and new values).
//   - Three std::vectors in one struct and free functions; no command objects, no virtual calls.
//
// Why a tree:
//   - Undoing and then editing keeps the old branch, so every state ever reached can be visited again.
//   - This is as in Vim's undo tree (`u`, `CTRL-R`, `g-`, `g+`, `:undo N`, `:earlier 10s`).
//
// Domains:
//   - What a change means is told by its domain (ChangeDomain).
//   - A domain is a static table of function pointers, one per kind of data.
//   - The caller binds it to its data for each call (DomainBinding).
//
// The picture (each box is a step row; the number is its index, which is also the order it was made in):
//
//        [0] root ── [1] Add node ── [2] Move ── [3] Edit Roughness          <- undone, kept as a branch
//                                          └──── [4] Connect  (current)      <- made after undoing 3
//
//   Undo from 4 goes to 2; Redo from 2 goes back to 4 (the branch you came from); JumpToStep(3) undoes 4, then redoes 3.
//   Earlier / Later walk the indices: from 4, Earlier(1) is 3 (Vim's g-), even though 3 is on another branch.
//
// USAGE:
//   undo::UndoHistory history = undo::CreateHistory();
//   undo::BeginStep(history, "Move", undo::NO_COALESCE_KEY);
//   undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, {}, ...);     // or RecordChange / RecordRowsDiff / a domain's own
//   undo::EndStep(history);
//   const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, object, objectType) };
//   undo::Undo(history, bindings);   undo::Redo(history, bindings);   undo::JumpToStep(history, bindings, 3);
//
// In the debugger:
//   - Every row reads without help: labels and field paths are char arrays.
//   - The domain and the value type are one pointer away (m_Domain->m_Name, m_ValueType->m_Name).
//   - Source/Undo/Undo.natvis (linked into the PDB) and Source/Undo/GDB/UndoPrinters.py show the tree as rows with typed
//     old and new values.
//
// Who calls it: Source/Graph (graph::Graph::m_History), the editor documents, scene editing.

#pragma once

#include <span>
#include <vector>

#include "Core/BasicTypes.h"

namespace reflect
{
	struct TypeInfo;
	struct FieldInfo;
} // namespace reflect

namespace undo
{
	inline constexpr u32 NO_STEP = 0xffffffffu;
	inline constexpr u32 ROOT_STEP = 0; // the state when the history was created or cleared
	inline constexpr u64 NO_COALESCE_KEY = 0; // every BeginStep with this key makes a new step
	inline constexpr u32 NO_STEP_LIMIT = 0; // UndoHistory::m_StepLimit: keep every step
	// what the editor documents use (Vim default undolevels)
	inline constexpr u32 DEFAULT_STEP_LIMIT = 1000;
	// UndoHistory::m_ByteLimit: 256 MiB
	inline constexpr u64 DEFAULT_BYTE_LIMIT = 256ull * 1024ull * 1024ull;
	// A history above its byte limit is pruned to the limit less this fraction of it, so one rebuild pays for many edits.
	inline constexpr u64 BYTE_PRUNE_SLACK_DIVISOR = 4;
	// bytes of UndoStep::m_Label, terminator included (longer labels are cut)
	inline constexpr u32 LABEL_CAPACITY = 48;
	inline constexpr u32 PATH_CAPACITY = 40; // bytes of UndoChange::m_Path, terminator included

	enum class UndoError : u8
	{
		NONE,
		NOTHING_TO_UNDO,
		NOTHING_TO_REDO,
		NO_SUCH_STEP,
		STEP_IS_OPEN, // navigation while a step is being recorded
		NO_OPEN_STEP, // EndStep / CancelStep without BeginStep
		UNBOUND_DOMAIN, // a change's domain has no binding in this call
		// A step holds a generic patch that does not suit its target (nothing of the step is written), or a domain
		// refused a change: a bug (asserted). The walk stops there.
		APPLY_FAILED,
		// A domain refused a change, and then refused to put back one the walk had already written. The state matches
		// neither side of the step and the history did not move: the caller must reload the document.
		ROLLBACK_FAILED,
	};

	enum class ApplyDirection : u8
	{
		REVERT, // write the old side (undo)
		APPLY, // write the new side (redo)
	};

	// How the payload bytes are written back by the generic apply (ApplyFieldChange). A domain with its own m_Apply defines
	// the meaning of its payload itself and leaves this at BYTES.
	enum class PayloadEncoding : u8
	{
		BYTES, // m_OldSize == m_NewSize bytes copied to target + m_Offset
		STRING, // the characters of a std::string at target + m_Offset
		VECTOR, // the elements of a std::vector at target + m_Offset, resized through m_Field->m_VectorOperations
	};

	struct UndoHistory;
	struct UndoChange;

	// Writes one side of `change` into the data of the domain. `context` is the pointer bound to the domain for this call.
	using ApplyChangeFunction =
		UndoError (*)(void* context, const UndoHistory& history, const UndoChange& change, ApplyDirection direction);

	// The object a generic patch may write. Nothing outside its m_Size bytes is written.
	struct PatchTarget
	{
		void* m_Object = nullptr;
		u32 m_Size = 0; // bytes of the object
		// The reflected type of the object, which strings and vectors need. Null: plain bytes, byte patches only.
		const reflect::TypeInfo* m_Type = nullptr;
	};

	// The object a byte patch targets (generic apply), from the change's target index and generation. Null function: the
	// bound context itself is the object, described by DomainBinding::m_ObjectSize and m_ObjectType.
	using ResolveTargetFunction = PatchTarget (*)(void* context, const UndoChange& change);
	// Called for every change the history forgets (ClearHistory, CancelStep), after it was reverted when it was applied,
	// and for the changes of a step DropUnchangedStep takes out, whose two sides are equal: the place to release what
	// only the history kept alive (the graph frees retired rows here). Optional.
	using ReleaseChangeFunction = void (*)(void* context, const UndoHistory& history, const UndoChange& change);

	// True when the payload of `change` has the shape the domain's m_Apply needs. Loading a history file runs it for every
	// change of the domain, so a file that is well formed but holds a malformed payload is refused up front instead of
	// failing an apply half way through a step. Optional (only a domain with its own m_Apply needs one).
	using ValidateChangeFunction = bool (*)(const UndoHistory& history, const UndoChange& change);

	// A kind of data that can be undone, as a static constant (`constexpr undo::ChangeDomain GRAPH_CHANGES = {...}`).
	// Rows point at it, so the debugger shows m_Domain->m_Name and the op name.
	struct ChangeDomain
	{
		const char* m_Name = "";
		// m_OpNames[change.m_Op], m_OpCount entries; null = ops are unnamed
		const char* const* m_OpNames = nullptr;
		u32 m_OpCount = 0;
		// null: the generic byte patch (ApplyFieldChange) on the resolved target
		ApplyChangeFunction m_Apply = nullptr;
		ResolveTargetFunction m_Resolve = nullptr;
		ReleaseChangeFunction m_Release = nullptr;
		ValidateChangeFunction m_Validate = nullptr;
	};

	// The data a domain works on during one call: navigation takes a span of these, one per domain the history holds.
	struct DomainBinding
	{
		const ChangeDomain* m_Domain = nullptr;
		void* m_Context = nullptr;
		// For a domain without m_Apply and m_Resolve: the object at m_Context, as PatchTarget::m_Size and m_Type.
		u32 m_ObjectSize = 0; // 0: no patch that writes a byte is accepted
		const reflect::TypeInfo* m_ObjectType = nullptr;
	};

	// The binding of such a domain to `object`; `type` is its reflected type, needed for string and vector changes.
	template <typename T>
	DomainBinding BindObject(const ChangeDomain* domain, T& object, const reflect::TypeInfo* type = nullptr)
	{
		return
		{
			.m_Domain = domain,
			.m_Context = &object,
			.m_ObjectSize = static_cast<u32>(sizeof(T)),
			.m_ObjectType = type,
		};
	}

	// One state of the data. Row i of UndoHistory::m_Steps; i is the creation order (Vim's sequence number).
	struct UndoStep
	{
		char m_Label[LABEL_CAPACITY] = {}; // "Add node", "Edit Roughness"
		u32 m_Parent = NO_STEP; // the state this edit was made on; NO_STEP for the root
		u32 m_FirstChild = NO_STEP; // newest branch made from this state
		u32 m_NextSibling = NO_STEP; // next older branch made from the same parent
		// the child Redo follows: the one undone most recently, else the newest
		u32 m_RedoChild = NO_STEP;
		u32 m_Depth = 0; // edges from the root
		// the step's changes: m_Changes[m_FirstChange, m_FirstChange + m_ChangeCount)
		u32 m_FirstChange = 0;
		u32 m_ChangeCount = 0;
		u64 m_TimeMs = 0; // milliseconds since CreateHistory when the step was recorded
		// equal nonzero keys on consecutive edits merge into this step
		u64 m_CoalesceKey = NO_COALESCE_KEY;
		// names the state while pruning renumbers the rows (FindStepByID); rises with the row index
		u32 m_Id = 0;
	};

	// One change of one step: what it touched, who applies it, and where its old and new bytes are.
	struct UndoChange
	{
		const ChangeDomain* m_Domain = nullptr;
		u16 m_Op = 0; // domain operation (graph: ADD_NODE, ...); 0 for byte patches
		PayloadEncoding m_Encoding = PayloadEncoding::BYTES;
		u32 m_TargetIndex = 0; // slot, row or handle index: the domain's own meaning
		u32 m_TargetGeneration = 0; // handle generation, 0 when the target is not a handle
		// type of the payload when known (f32, NodeSettings); else null
		const reflect::TypeInfo* m_ValueType = nullptr;
		// the reflected field changed, when the change is one
		const reflect::FieldInfo* m_Field = nullptr;
		// "m_Settings.m_Roughness", "node 12": for people, never read by code
		char m_Path[PATH_CAPACITY] = {};
		u32 m_Offset = 0; // byte offset of the patch inside the target
		u32 m_OldBegin = 0; // old bytes: m_Bytes[m_OldBegin, m_OldBegin + m_OldSize)
		u32 m_OldSize = 0;
		u32 m_NewBegin = 0; // new bytes: m_Bytes[m_NewBegin, m_NewBegin + m_NewSize)
		u32 m_NewSize = 0;
	};

	// A change of a reopened step as it was before the open edit first wrote over its new bytes (CancelStep restores).
	struct ReopenedChange
	{
		u32 m_Change = 0; // row of UndoHistory::m_Changes
		u32 m_NewBegin = 0; // where its new bytes were in m_Bytes
		u32 m_NewSize = 0;
		// the copy of those bytes: m_ReopenedBytes[m_SavedBegin, m_SavedBegin + m_NewSize)
		u32 m_SavedBegin = 0;
	};

	struct UndoHistory
	{
		// [0] = root; appended in creation order, removed only by ClearHistory and PruneHistory
		std::vector<UndoStep> m_Steps;
		// grouped by step: a step is complete before the next one starts
		std::vector<UndoChange> m_Changes;
		std::vector<u8> m_Bytes; // payload arena
		u32 m_Current = ROOT_STEP; // the state the data is in
		// the state last saved (NO_STEP: never saved since a change) -> IsModified
		u32 m_Saved = ROOT_STEP;
		u32 m_OpenStep = NO_STEP; // the step being recorded between BeginStep and EndStep
		u32 m_OpenDepth = 0; // nesting of BeginStep; the outermost pair makes the step
		// the open step is an earlier step that coalesced (RecordChange merges into it)
		bool m_IsReopened = false;
		// changes the reopened step had before this edit (CancelStep keeps them)
		u32 m_ReopenedChangeCount = 0;
		// size of m_Bytes before this edit (CancelStep cuts back to it)
		u32 m_ReopenedByteCount = 0;
		// the kept changes this edit wrote over, in the order it did
		std::vector<ReopenedChange> m_ReopenedChanges;
		std::vector<u8> m_ReopenedBytes; // their new bytes from before this edit
		// the parent's redo child before BeginStep (restored when dropped)
		u32 m_RedoChildBeforeOpenStep = NO_STEP;
		u64 m_StartTicks = 0; // steady clock at CreateHistory (milliseconds)
		// most steps kept besides the root; PruneHistory enforces it (Vim undolevels)
		u32 m_StepLimit = NO_STEP_LIMIT;
		u64 m_ByteLimit = DEFAULT_BYTE_LIMIT; // most HistoryBytes kept; PruneHistory enforces it
		// true during PruneHistory's m_Release calls (later changes survive)
		bool m_IsPruning = false;
		u32 m_NextStepId = 1; // UndoStep::m_Id of the next new step (the first root has 0)
		// Edits the document took but the history refused to record because its payload would pass 4 GB (RecordChange). They
		// cannot be undone; the history panel says so. ClearHistory resets it (the new root is the document as it is).
		u32 m_RefusedChangeCount = 0;
	};

	// Description of one change for RecordChange (everything but the bytes).
	struct ChangeDesc
	{
		const ChangeDomain* m_Domain = nullptr;
		u16 m_Op = 0;
		PayloadEncoding m_Encoding = PayloadEncoding::BYTES;
		u32 m_TargetIndex = 0;
		u32 m_TargetGeneration = 0;
		const reflect::TypeInfo* m_ValueType = nullptr;
		const reflect::FieldInfo* m_Field = nullptr;
		const char* m_Path = "";
		u32 m_Offset = 0;
	};

	// ---- Life time -----------------------------------------------------------------------------------------------------
	UndoHistory CreateHistory(u32 stepLimit = NO_STEP_LIMIT);

	// Forgets every step but a new root (the current data). Each change is first passed to its domain's m_Release.
	// Both limits stay. When steps were forgotten, the new root has an id none of them had. Modified data stays
	// modified (IsModified) until the next MarkSaved.
	void ClearHistory(UndoHistory& history, std::span<const DomainBinding> bindings);

	// ---- Pruning -------------------------------------------------------------------------------------------------------
	void SetStepLimit(UndoHistory& history, u32 limit); // NO_STEP_LIMIT: any number of steps

	void SetByteLimit(UndoHistory& history, u64 limit); // in bytes, as HistoryBytes counts them

	// Drops the oldest states while the tree holds more than m_StepLimit steps besides the root.
	// It also drops them while HistoryBytes is above m_ByteLimit.
	// Returns the steps dropped.
	//
	// How it drops:
	//   - The oldest state goes first: the root is removed.
	//   - The child on the way to the current state becomes the new root.
	//     Its changes are now part of the data and are forgotten.
	//   - Every other branch of the old root is dropped with all its steps.
	//   - Each forgotten change is passed to its domain's m_Release first.
	//     The graph frees the rows only that change kept alive.
	//
	// Memory and ids:
	//   - Then the rows and the byte arena are rebuilt without the dropped parts.
	//   - So the memory comes back and the 32-bit payload offsets restart.
	//   - Step numbers change; step ids (UndoStep::m_Id) stay, so a caller that remembers a state keeps its id.
	//   - Above the byte limit the arena is also packed, with or without dropped steps.
	//   - A drag over a value that changes its size leaves holes.
	//
	// Byte limit:
	//   - Above it, it drops down to that limit less 1 / BYTE_PRUNE_SLACK_DIVISOR of it.
	//   - So the next edits fit without another rebuild.
	//
	// What stays:
	//   - The state before the current one stays while the current state and its redo side fit under the full limits below it.
	//   - So the newest edit can still be undone: then the oldest branches beside the current state's are dropped instead.
	//   - When the current state is the newest step, the state before it stays even if that step alone is above the byte limit.
	//   - It stops at the current state: the steps below it (the redo side) are never dropped.
	//   - So the tree can stay above a limit when the current state is near the root or the newest step is large.
	//
	// When to call:
	//   - It does nothing while a step is open.
	//   - Call it after EndStep (the recording functions have no bindings, so they cannot release).
	u32 PruneHistory(UndoHistory& history, std::span<const DomainBinding> bindings);

	// True when `change`, a row of history.m_Changes, belongs to a step between the root and the current state. For a
	// m_Release called while m_IsPruning is set (the other callers of m_Release forget every change they pass).
	bool IsChangeApplied(const UndoHistory& history, const UndoChange& change);

	// ---- Recording -----------------------------------------------------------------------------------------------------
	// Opens a step on top of the current state. Nests: only the outermost BeginStep / EndStep pair makes a step (inner labels
	// are ignored). With a nonzero `coalesceKey` equal to the current step's key, when the current step is the newest step and
	// has no branches and is not the saved state, the current step is reopened instead (a slider drag is one step).
	void BeginStep(UndoHistory& history, const char* label, u64 coalesceKey = NO_COALESCE_KEY);

	// Closes the step. A step without changes is dropped (the current state stays where it was). NO_OPEN_STEP when none is open.
	UndoError EndStep(UndoHistory& history);

	// Reverts the open step's changes (newest first), releases and drops them, closes every nesting level.
	//
	// Effect:
	//   - A failed multi-part edit leaves no step behind.
	//   - A reopened (coalescing) step stays as it was before this edit: changes merged into older ones are written back too.
	//   - NO_OPEN_STEP when none is open.
	//
	// Checked first:
	//   - What it writes is checked first, as for Undo and Redo.
	//   - That is the changes to revert, and those of them a reopened step keeps and applies again.
	//   - When that check returns UNBOUND_DOMAIN or APPLY_FAILED, nothing is written and the step stays open.
	//
	// Errors past the check:
	//   - A change the check cannot see into may still be refused (a bug, asserted).
	//   - That is a domain's own m_Apply, or an m_Resolve target beside one.
	//   - The error is returned and the data may be left part way.
	//   - The step stays open when a revert is refused.
	//   - It is closed, holding its changes from before this edit, when a kept change is refused as it is applied again.
	UndoError CancelStep(UndoHistory& history, std::span<const DomainBinding> bindings);

	bool IsStepOpen(const UndoHistory& history);

	// Ends a drag: the current step no longer merges with the next edit of the same key (mouse release, a tour step).
	void EndCoalescing(UndoHistory& history);

	// Takes the current step out of the tree when every byte it wrote ends on the value it had before the step.
	//
	// When to call:
	//   - This is the case after a cancelled drag: call it before EndCoalescing.
	//
	// Which steps:
	//   - Only a step that can still merge with another edit is looked at.
	//   - That is one with a coalescing key, the newest one, without branches and not saved.
	//
	// Effect:
	//   - Nothing is written, as the data is as before already.
	//   - Every domain of the step must be bound: each change is passed to its m_Release.
	//   - Redo then follows the branch it followed before the step was made.
	//
	// Domains with their own m_Apply:
	//   - For such a domain this relies on old bytes that say what REVERT leaves and new bytes that say what APPLY leaves.
	//   - A change of such a domain without any byte keeps the step.
	//
	// Returns true when the step was dropped; otherwise, also while a step is open, nothing changes.
	bool DropUnchangedStep(UndoHistory& history, std::span<const DomainBinding> bindings);

	// Appends one change to the open step; with no step open, it is its own step labelled `desc.m_Path`.
	//
	// Merging in a reopened (coalescing) step:
	//   - A change with the same domain, op, target, offset and encoding gets the new bytes instead.
	//     Its old bytes stay.
	//   - Byte patches (as many old bytes as new ones) may cover another range in each edit.
	//   - One inside an earlier patch of the target is written into it.
	//   - One that reaches outside is appended as a patch covering both.
	//     When the two name different fields, the new patch is appended as it was recorded instead.
	//
	// Order:
	//   - A change of a whole table (UndoRows.h, WHOLE_TABLE) and a change of one row of the same domain and op keep their order.
	//   - Nothing merges back past the other.
	void RecordChange(UndoHistory& history, const ChangeDesc& desc, std::span<const u8> oldBytes, std::span<const u8> newBytes);

	// ---- Navigation (Vim's model) --------------------------------------------------------------------------------------
	// u: to the parent
	UndoError Undo(UndoHistory& history, std::span<const DomainBinding> bindings);

	// CTRL-R: to the redo child
	UndoError Redo(UndoHistory& history, std::span<const DomainBinding> bindings);

	// :undo N. The walk is a series of Undo and Redo calls: when one fails, the first error is returned and the history
	// stays at the step it had reached (a consistent step between the start and `step`, not the start), with the redo
	// children set along the way, except that the step it stopped on keeps the redo child it had before the failed redo.
	// The caller checks the result and, if it must be at `step`, reads m_Current.
	UndoError JumpToStep(UndoHistory& history, std::span<const DomainBinding> bindings, u32 step);

	// g-, :earlier N
	UndoError Earlier(UndoHistory& history, std::span<const DomainBinding> bindings, u32 count);

	// g+, :later N
	UndoError Later(UndoHistory& history, std::span<const DomainBinding> bindings, u32 count);

	// The newest step recorded at or before `timeMs` (milliseconds since CreateHistory); :earlier 10s is
	// JumpToTime(history, bindings, TimeAgoMs(history, 10000)).
	UndoError JumpToTime(UndoHistory& history, std::span<const DomainBinding> bindings, u64 timeMs);

	// Which branch Redo follows from `step` (undotree's branch switch without moving). NO_SUCH_STEP when `child` is not a child.
	UndoError SelectRedoChild(UndoHistory& history, u32 step, u32 child);

	// ---- Queries -------------------------------------------------------------------------------------------------------
	bool CanUndo(const UndoHistory& history);

	bool CanRedo(const UndoHistory& history);

	const char* UndoLabel(const UndoHistory& history); // label of the step Undo reverts, or ""

	const char* RedoLabel(const UndoHistory& history); // label of the step Redo applies, or ""

	u32 StepCount(const UndoHistory& history); // the root included

	// The row of the step with this UndoStep::m_Id, or NO_STEP when the history no longer holds it (pruned, cleared).
	// The id of a step that was dropped before it got a change (empty or cancelled) is given to the next new step.
	u32 FindStepByID(const UndoHistory& history, u32 id);

	// `step` must be a valid row index.
	u32 ChildCount(const UndoHistory& history, u32 step);

	// Both arguments must be valid row indices in the same history; either may be the result.
	u32 CommonAncestor(const UndoHistory& history, u32 first, u32 second);

	// `step` must be a valid row index; the view borrows history storage and may be invalidated by edits.
	std::span<const UndoChange> StepChanges(const UndoHistory& history, u32 step);

	// The view borrows the history byte arena and may be invalidated by edits or pruning.
	std::span<const u8> OldBytes(const UndoHistory& history, const UndoChange& change);

	// The view borrows the history byte arena and may be invalidated by edits or pruning.
	std::span<const u8> NewBytes(const UndoHistory& history, const UndoChange& change);

	// The side `direction` writes: old bytes for REVERT, new bytes for APPLY.
	std::span<const u8> BytesToWrite(const UndoHistory& history, const UndoChange& change, ApplyDirection direction);

	const char* OpName(const UndoChange& change); // the domain's name of m_Op, or ""

	u64 NowMs(const UndoHistory& history); // milliseconds since CreateHistory

	// NowMs less the duration; 0 for a younger history
	u64 TimeAgoMs(const UndoHistory& history, u64 durationMs);

	u64 HistoryBytes(const UndoHistory& history); // memory held by the rows and the arena

	// Saved state: MarkSaved after a successful save; IsModified compares the current state with it (Vim's 'modified').
	// A change recorded, or taken back by CancelStep, in a step that was saved while open makes it modified again.
	void MarkSaved(UndoHistory& history);

	bool IsModified(const UndoHistory& history);

	// ---- Generic apply -------------------------------------------------------------------------------------------------
	// Writes one side of a byte, string or vector change into `target` (the object the domain resolved).
	//
	// Who calls it:
	//   - Every domain without its own m_Apply uses it.
	//   - A domain with its own m_Apply may call it for its plain field changes.
	//
	// APPLY_FAILED, with nothing written, unless the change suits the target:
	//   - a byte patch ends inside the object;
	//   - a byte patch with m_Field holds no more than that field, which is plain data;
	//   - a string or vector change names a std::string field, or a std::vector field of plain elements;
	//   - in a reflected target, m_Field is where m_Offset says (nested structs and arrays of structs included);
	//   - in a reflected target, a byte patch without a field needs a type that is plain data as a whole;
	//   - a target without a type takes byte patches only.
	UndoError ApplyFieldChange
	(
		const PatchTarget& target,
		const UndoHistory& history,
		const UndoChange& change,
		ApplyDirection direction
	);

	// The built-in domain for "fields of one object": target unused, the bound context is the object (BindObject), payloads are
	// byte, string or vector patches (RecordFieldChange, RecordReflectedDiff).
	extern const ChangeDomain OBJECT_FIELDS;
} // namespace undo
