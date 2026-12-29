// Source/Undo/UndoFile.h
// Saving the undo tree with its document (Vim's undofile): the history survives a restart, branches included.
//
// Free functions turning the three tables into bytes and back; no stream objects, errors are values.
//
// Names instead of pointers:
//   - A live history holds pointers to static tables: the change domain, the reflected value type and field of a change.
//   - They mean nothing in another run.
//   - The file stores names and ids instead and the reader looks them up again.
//
// What is stored for them:
//   - domain: m_Name of the ChangeDomain. The caller lists the domains this build knows in UndoFileContext::m_Domains.
//   - value type: reflect::TypeInfo::m_Id, found through the registry.
//   - field: the id of the struct that owns it, its index and its name hash.
//     The hash is checked, so a reordered struct is refused instead of patching the wrong field.
//
// What the file does NOT carry is the target:
//   - A change names a row, slot or handle of the document's data, so a history only fits the document state it was saved with.
//   - UndoFileContext::m_DocumentHash is a hash of that saved state, written into the file and compared on load.
//   - Vim stores the hash of the text for the same reason.
//   - A mismatch is DOCUMENT_CHANGED and the history is not loaded.
//
// File layout:
//   - Little-endian, written with memcpy of plain integers, one field after the other, no padding.
//   - u32 magic "PUDO" | u32 version | u64 document hash | u32 step count | u32 change count | u32 byte count
//   - u32 current | u32 saved | u32 step limit | u32 domain count | u32 next step id
//   - per domain: u32 length, the name bytes
//
//   - steps: label[LABEL_CAPACITY], parent, first child, next sibling, redo child, depth, first change, change count
//     (u32 each), time (u64), coalesce key (u64), id (u32)
//   - time is milliseconds since 1970, or since the start of the history in an older file.
//
//   - changes: domain index (u32 into the domain table), op (u16), encoding (u8), target index, target generation (u32 each),
//     value type id (u64, 0 = none), field owner id (u64, 0 = none), field index (u32), field name hash (u64),
//     path[PATH_CAPACITY], offset, old begin, old size, new begin, new size (u32 each)
//   - bytes: the payload arena
//   - u64 checksum: core::HashBytes64 (XXH3) of every byte before it
//
// Checksum and versions:
//   - The checksum finds accidental damage (a changed offset or payload would patch the wrong bytes).
//   - It is no protection against a file made to do harm.
//   - A new field goes at the end of its record with a new UNDO_FILE_VERSION.
//   - A reader reads the version of its context only and refuses every other one.
//
// USAGE:
//   const undo::ChangeDomain* const domains[] = { &MY_CHANGES, &undo::OBJECT_FIELDS };
//   const undo::UndoFileContext context = { .m_Domains = domains, .m_Registry = &registry, .m_DocumentHash = hashOfSavedText };
//   std::vector<u8> bytes;
//   if (undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK) { ...write bytes next to the document... }
//   undo::UndoHistory loaded;
//   if (undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK) { document.m_History = std::move(loaded); }
//
// Who calls it: Editor/DocumentFile (the .undo file beside a document), the tests.

#pragma once

#include <span>
#include <vector>

#include "Core/BasicTypes.h"

namespace undo
{
	struct ChangeDomain;
	struct UndoHistory;
} // namespace undo

namespace reflect
{
	struct Registry;
} // namespace reflect

namespace undo
{
	// "PUDO" as a little-endian u32: the first four bytes of a file.
	inline constexpr u32 UNDO_FILE_MAGIC = 0x4F445550;
	inline constexpr u32 UNDO_FILE_VERSION = 3;
	// The same layout, for a history whose targets are slots of a grown table: version 3 readers that number such slots
	// in another order (core::GrowSlotTable) must not read the file.
	inline constexpr u32 UNDO_FILE_VERSION_GROWN_TABLE = 4;
	// the checksum at the end of a file
	inline constexpr u32 UNDO_FILE_CHECKSUM_BYTES = sizeof(u64);
	// longest domain name a file may hold (a larger length is a damaged file)
	inline constexpr u32 UNDO_FILE_NAME_LIMIT = 256;

	enum class UndoFileStatus : u8
	{
		OK,
		STEP_IS_OPEN, // writing while a step is being recorded
		UNKNOWN_DOMAIN, // a change's domain is not in UndoFileContext::m_Domains (writing), or the file names one this build lacks (reading)
		UNKNOWN_TYPE, // a value type or field owner is not in the registry (or there is no registry)
		// The struct changed since the file was written: the field index is out of range, its name hash differs, or its
		// type is not the change's value type.
		UNKNOWN_FIELD,
		BAD_MAGIC, // not an undo file
		UNSUPPORTED_VERSION, // written in another version of the format (an older or a newer build)
		TRUNCATED, // the data ends before what the header promises
		// The checksum differs, an index or range leaves its table, the tree is not parent-before-child, or a
		// payload does not suit its field (UndoHistory.h, ApplyFieldChange; the two sides of a generic byte patch must
		// also be equally long).
		MALFORMED,
		TOO_LARGE, // writing: the step, change or payload count does not fit the file's u32 fields (4 GB)
		DOCUMENT_CHANGED, // the document state the file was saved with is not the one now
	};

	// Returns a static string, or an empty string for an unrecognized status.
	const char* GetUndoFileStatusName(UndoFileStatus status);

	struct UndoFileContext
	{
		// every domain this build can load, looked up by m_Name
		std::span<const ChangeDomain* const> m_Domains;
		// finalized; needed only when a change has a value type or field
		const reflect::Registry* m_Registry = nullptr;
		// hash of the saved document state; the reader refuses a file with another one
		u64 m_DocumentHash = 0;
		// the version to write, and the only one that is read
		u32 m_Version = UNDO_FILE_VERSION;
		// Milliseconds since the file was written. The reader needs it only for a file without wall-clock times: its last step
		// is taken to be that old.
		u64 m_FileAgeMs = 0;
	};

	// `bytes` is replaced by the file when OK is returned and left as it is otherwise.
	[[nodiscard]] UndoFileStatus WriteHistory
	(
		const UndoHistory& history,
		const UndoFileContext& context,
		std::vector<u8>& bytes
	);

	// `history` is replaced only when OK is returned. The loaded history is at its saved current state and has no open step.
	// Its clock has moved on by the time the file was closed and is never before the last saved step, so new edits sort after
	// the old ones in JumpToTime. No loaded step coalesces with a later edit. `history` keeps the step limit and the byte
	// limit it had: they are settings of the running program.
	[[nodiscard]] UndoFileStatus ReadHistory(std::span<const u8> bytes, const UndoFileContext& context, UndoHistory& history);
} // namespace undo
