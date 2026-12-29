// Source/Undo/UndoReflect.h
// Recording undo changes of reflected data.
//
// How it works:
//   - The generated reflection (Source/Reflect) says where each field is, how big it is and what type it has.
//   - So any reflected struct is undoable without code of its own.
//   - A new field in a reflected struct is undoable after a rebuild.
//   - Free functions over reflect::TypeInfo tables; the changes go into the undo tables (UndoHistory.h).
//
// USAGE:
//   Settings before = settings;
//   ... edit settings ...
//   undo::BeginStep(history, "Edit settings");
//   undo::RecordReflectedDiff(history, &undo::OBJECT_FIELDS, {}, *reflect::TypeOf<Settings>(registry), &before, &settings);
//   undo::EndStep(history);
//   const undo::DomainBinding bindings[] =
//       { undo::BindObject(&undo::OBJECT_FIELDS, settings, reflect::TypeOf<Settings>(registry)) };
//   undo::Undo(history, bindings);
//
// What is recorded per field:
//   - Builtin values, enums and fixed arrays of plain data as bytes.
//   - std::string as its text.
//   - std::vector of trivially copyable elements as its elements.
//   - Nested structs field by field.
//   - A std::vector whose elements hold strings or vectors cannot be copied as bytes and is skipped.
//     It is counted in RecordedDiff::m_SkippedCount.
//
// Who calls it:
//   - The tests (Source/Undo/Tests).
//   - The editor records its settings as byte patches through the document's own domain (Source/Editor/DocumentTables.cpp).

#pragma once

#include "Undo/UndoHistory.h"

namespace undo
{
	// Which object of a domain a change targets (a handle's index and generation, or a row index and 0).
	struct ChangeTarget
	{
		u32 m_Index = 0;
		u32 m_Generation = 0;
	};

	struct RecordedDiff
	{
		u32 m_ChangeCount = 0; // fields recorded
		// changed fields that could not be recorded (vectors of non-trivial elements)
		u32 m_SkippedCount = 0;
	};

	// True when values of `type` can be copied as bytes (no std::string or std::vector inside, at any depth).
	bool IsTriviallyCopyable(const reflect::TypeInfo& type);

	// True when `size` payload bytes in `encoding` can be written into `field`: any text into a std::string,
	// whole elements into a std::vector of plain data, at most the field's own bytes into a field of plain data.
	bool IsPayloadValidForField(const reflect::FieldInfo& field, PayloadEncoding encoding, u64 size);

	// Compares `before` and `after` (both of `type`) field by field and records one change per changed field.
	// `pathPrefix` starts every m_Path ("m_Settings." gives "m_Settings.m_Roughness"); `baseOffset` is added to every
	// field offset (the struct sits at that offset inside the domain's target).
	RecordedDiff RecordReflectedDiff
	(
		UndoHistory& history,
		const ChangeDomain* domain,
		ChangeTarget target,
		const reflect::TypeInfo& type,
		const void* before,
		const void* after,
		u32 baseOffset = 0,
		const char* pathPrefix = ""
	);

	// Records one reflected field at `offset` (from the target's start) with its old and new value (pointers to the field
	// itself, of field.m_Type). False when the field cannot be recorded (a vector of non-trivial elements) or did not change.
	bool RecordFieldChange
	(
		UndoHistory& history,
		const ChangeDomain* domain,
		ChangeTarget target,
		const reflect::FieldInfo& field,
		u32 offset,
		const void* oldValue,
		const void* newValue,
		const char* path = nullptr
	);
} // namespace undo
