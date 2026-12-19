// Source/UI/Tests/InspectorAllocationTests.cpp
// The inspector headless (one ImGui context, no backend): a frame without an edit takes nothing from the global heap, nor a
// frame of a drag once the edit list has its rows; an edit carries the whole field, and a drag edits the field in its own
// type and range.
// Its own executable, because it replaces the global operator new to count: these are operator new counts. ImGui allocates
// through the C runtime (its own allocator functions), which is not counted; only the containers of the inspector itself are.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Reflect/VectorOperations.h"
#include "UI/Inspector.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 640.0f;
	constexpr f32 DISPLAY_HEIGHT = 480.0f;
	constexpr u32 WARM_UP_FRAMES = 3; // a new window sizes itself on its first frames
	constexpr u32 COUNTED_FRAMES = 3;
	constexpr u32 ARRAY_ELEMENTS = 6; // two more than one line of drag fields holds
	constexpr u32 FIRST_ELEMENT_OF_SECOND_LINE = 4;
	// from the left edge of a drag row: inside its first field
	constexpr f32 FIRST_FIELD_INSET_PIXELS = 8.0f;
	constexpr f32 DRAG_DISTANCE_PIXELS = 40.0f;
	constexpr int LEFT_MOUSE_BUTTON = 0;

	// Counts the global heap allocations of this test executable while m_IsCounting is set. The replaced operator new
	// below forwards to the C runtime. Atomics only keep a stray thread from tearing the numbers.
	struct HeapAllocationCounter
	{
		std::atomic<bool> m_IsCounting{ false };
		std::atomic<u64> m_Count{ 0 };
	};

	HeapAllocationCounter g_HeapCounter;

	void* CountedAllocate(std::size_t size, std::size_t alignment)
	{
		if (g_HeapCounter.m_IsCounting.load(std::memory_order_relaxed))
		{
			g_HeapCounter.m_Count.fetch_add(1, std::memory_order_relaxed);
		}

		void* memory = nullptr;
#if defined(_WIN32)
		memory = _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
		memory = std::aligned_alloc(alignment, ((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment);
#endif
		if (memory == nullptr)
		{
			throw std::bad_alloc();
		}

		return memory;
	}

	void CountedFree(void* memory)
	{
#if defined(_WIN32)
		_aligned_free(memory);
#else
		std::free(memory);
#endif
	}

	struct Probe
	{
		bool m_IsOn = true;
		f32 m_Ratio = 0.5f;
		i32 m_Count = 3;
		u32 m_Mode = 1;
		f32 m_Values[ARRAY_ELEMENTS] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f };
	};

	constexpr reflect::EnumValue MODE_VALUES[] =
	{
		{ .m_Name = "FIRST", .m_Value = 0 },
		{ .m_Name = "SECOND", .m_Value = 1 },
	};

	// The reflected types of the probe's fields, written by hand: this test needs no generated tables.
	struct ProbeTypes
	{
		reflect::TypeInfo m_Bool{};
		reflect::TypeInfo m_Float{};
		reflect::TypeInfo m_Integer{};
		reflect::TypeInfo m_Mode{};
	};

	reflect::TypeInfo MakeType(const char* name, reflect::TypeCode code, u32 size)
	{
		reflect::TypeInfo type{};
		type.m_Name = name;
		type.m_Type = code;
		type.m_Size = size;

		return type;
	}

	ProbeTypes MakeProbeTypes()
	{
		ProbeTypes types;
		types.m_Bool = MakeType("bool", reflect::TypeCode::BOOL, sizeof(bool));
		types.m_Float = MakeType("f32", reflect::TypeCode::F32, sizeof(f32));
		types.m_Integer = MakeType("i32", reflect::TypeCode::I32, sizeof(i32));
		types.m_Mode = MakeType("Mode", reflect::TypeCode::ENUM, sizeof(u32));
		types.m_Mode.m_EnumValues = MODE_VALUES;
		types.m_Mode.m_EnumValueCount = static_cast<u32>(std::size(MODE_VALUES));

		return types;
	}

	ui::InspectorRow MakeRow(ui::InspectorWidget widget, const char* name, const reflect::TypeInfo& type, size_t offset)
	{
		ui::InspectorRow row;
		row.m_Widget = widget;
		row.m_Label = name;
		row.m_FieldPath = name;
		row.m_FieldType = &type;
		row.m_Offset = static_cast<u32>(offset);
		row.m_Step = 1.0;

		return row;
	}

	// One row per editable widget; the array row comes last, so it is the last item of a drawn frame.
	std::vector<ui::InspectorRow> MakeProbeRows(const ProbeTypes& types)
	{
		std::vector<ui::InspectorRow> rows =
		{
			MakeRow(ui::InspectorWidget::CHECKBOX, "m_IsOn", types.m_Bool, offsetof(Probe, m_IsOn)),
			MakeRow
			(
			ui::InspectorWidget::DRAG_FLOAT,
			"m_Ratio",
			types.m_Float,
			offsetof(Probe, m_Ratio)
			),
			MakeRow
			(
			ui::InspectorWidget::DRAG_INT,
			"m_Count",
			types.m_Integer,
			offsetof(Probe, m_Count)
			),
			MakeRow(ui::InspectorWidget::COMBO, "m_Mode", types.m_Mode, offsetof(Probe, m_Mode)),
			MakeRow
			(
			ui::InspectorWidget::DRAG_FLOAT_ARRAY,
			"m_Values",
			types.m_Float,
			offsetof(Probe, m_Values)
			),
		};

		rows.back().m_ElementCount = ARRAY_ELEMENTS;

		return rows;
	}

	ImGuiContext* CreateHeadlessContext()
	{
		ImGuiContext* context = ImGui::CreateContext();
		ImGuiIO& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
		unsigned char* pixels = nullptr;
		int width = 0;
		int height = 0;
		// no renderer backend: the atlas is built here
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

		return context;
	}

	struct DrawnFrame
	{
		u64 m_AllocationCount = 0; // inside DrawInspector
		ImVec2 m_LastItemMinimum; // of an array row: all its lines
		ImVec2 m_LastItemMaximum;
		f32 m_LineHeight = 0.0f; // of one line of drag fields
	};

	DrawnFrame DrawProbeFrame(const std::vector<ui::InspectorRow>& rows, const void* probe, ui::FieldEdits& edits)
	{
		DrawnFrame frame;
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
		ImGui::Begin("Inspector");
		frame.m_LineHeight = ImGui::GetFrameHeight();
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		ui::DrawInspector(rows, probe, 0, edits);
		g_HeapCounter.m_IsCounting.store(false);
		frame.m_AllocationCount = g_HeapCounter.m_Count.load();
		frame.m_LastItemMinimum = ImGui::GetItemRectMin();
		frame.m_LastItemMaximum = ImGui::GetItemRectMax();
		ImGui::End();
		ImGui::Render();

		return frame;
	}

	// Draws the rows until the window has its size, then presses on the first field of one line of the last row (0 = its
	// top line, which for a single-line row is the row) and drags it sideways. Returns the edits of the drag.
	std::vector<ui::FieldEdit> DragLastRow(const std::vector<ui::InspectorRow>& rows, const void* probe, u32 line, f32 distance)
	{
		ui::FieldEdits edits;
		DrawnFrame drawn;

		for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
		{
			drawn = DrawProbeFrame(rows, probe, edits);
		}

		ImGuiIO& io = ImGui::GetIO();
		const f32 x = drawn.m_LastItemMinimum.x + FIRST_FIELD_INSET_PIXELS;
		const f32 lineSpacing = drawn.m_LineHeight + ImGui::GetStyle().ItemSpacing.y;
		const f32 y = drawn.m_LastItemMinimum.y + static_cast<f32>(line) * lineSpacing + drawn.m_LineHeight * 0.5f;
		io.AddMousePosEvent(x, y);
		DrawProbeFrame(rows, probe, edits);
		io.AddMouseButtonEvent(LEFT_MOUSE_BUTTON, true);
		DrawProbeFrame(rows, probe, edits);
		CHECK(edits.m_Count == 0);
		io.AddMousePosEvent(x + distance, y);
		DrawProbeFrame(rows, probe, edits);
		io.AddMouseButtonEvent(LEFT_MOUSE_BUTTON, false);
		DrawProbeFrame(rows, probe, edits);

		const std::span<const ui::FieldEdit> made = ui::EditsOf(edits);

		return std::vector<ui::FieldEdit>(made.begin(), made.end());
	}
} // namespace

// Replacement global allocation functions (the whole test executable): count, then allocate. The default alignment goes through
// the same path so one release function matches every form.
void* operator new(std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

TEST_CASE("InspectorFrameWithoutAnEditDoesNotAllocate")
{
	ImGuiContext* context = CreateHeadlessContext();
	const ProbeTypes types = MakeProbeTypes();
	const std::vector<ui::InspectorRow> rows = MakeProbeRows(types);
	const Probe probe;
	ui::FieldEdits edits;

	for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
	{
		DrawProbeFrame(rows, &probe, edits);
	}

	for (u32 frame = 0; frame < COUNTED_FRAMES; ++frame)
	{
		CHECK(DrawProbeFrame(rows, &probe, edits).m_AllocationCount == 0);
	}

	CHECK(edits.m_Count == 0);
	ImGui::DestroyContext(context);
}

// Read-only values too: a long string, a list and a type that only has its name are formatted on the stack.
TEST_CASE("InspectorReadOnlyRowsDoNotAllocate")
{
	struct ReadOnlyProbe
	{
		std::string m_Path = "a string long enough to live on the heap, so a copy of it would allocate";
		std::vector<std::string> m_Names = { "first name of the list", "second name of the list" };
		u32 m_Other = 0;
	};

	ImGuiContext* context = CreateHeadlessContext();
	const reflect::TypeInfo stringType = MakeType("std::string", reflect::TypeCode::STRING, sizeof(std::string));

	const reflect::TypeInfo otherType =
		MakeType("probe::ATypeWithALongNameAndNoTextForm", reflect::TypeCode::STRUCT, sizeof(u32));

	const ReadOnlyProbe probe;
	// The containers can make the probe a non-standard-layout type, which offsetof does not take: offsets are measured.
	const auto offsetInProbe = [&probe](const void* member)
	{
		return static_cast<size_t>(static_cast<const u8*>(member) - reinterpret_cast<const u8*>(&probe));
	};

	std::vector<ui::InspectorRow> rows =
	{
		MakeRow
		(
		ui::InspectorWidget::READ_ONLY_TEXT,
		"m_Path",
		stringType,
		offsetInProbe(&probe.m_Path)
		),
		MakeRow
		(
		ui::InspectorWidget::READ_ONLY_TEXT,
		"m_Names",
		stringType,
		offsetInProbe(&probe.m_Names)
		),
		MakeRow
		(
		ui::InspectorWidget::READ_ONLY_TEXT,
		"m_Other",
		otherType,
		offsetInProbe(&probe.m_Other)
		),
	};

	rows[1].m_Container = reflect::ContainerType::VECTOR;
	rows[1].m_VectorOperations = reflect::VectorOperationsFor<std::vector<std::string>>();
	ui::FieldEdits edits;

	for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
	{
		DrawProbeFrame(rows, &probe, edits);
	}

	for (u32 frame = 0; frame < COUNTED_FRAMES; ++frame)
	{
		CHECK(DrawProbeFrame(rows, &probe, edits).m_AllocationCount == 0);
	}

	ImGui::DestroyContext(context);
}

TEST_CASE("InspectorEditCarriesTheWholeField")
{
	ImGuiContext* context = CreateHeadlessContext();
	const ProbeTypes types = MakeProbeTypes();
	const std::vector<ui::InspectorRow> rows = MakeProbeRows(types);
	const Probe probe;

	// Hover, press and drag the first field of the array row.
	const std::vector<ui::FieldEdit> edits = DragLastRow(rows, &probe, 0, DRAG_DISTANCE_PIXELS);

	REQUIRE(edits.size() == 1);
	const ui::FieldEdit& edit = edits.front();
	CHECK(edit.m_FieldPath == "m_Values");
	CHECK(edit.m_Offset == offsetof(Probe, m_Values));
	REQUIRE(edit.m_OldBytes.size() == sizeof probe.m_Values);
	REQUIRE(edit.m_NewBytes.size() == sizeof probe.m_Values);
	CHECK(std::memcmp(edit.m_OldBytes.data(), probe.m_Values, sizeof probe.m_Values) == 0);

	f32 edited[ARRAY_ELEMENTS] = {};
	std::memcpy(edited, edit.m_NewBytes.data(), sizeof edited);
	CHECK(edited[0] > probe.m_Values[0]);

	for (u32 i = 1; i < ARRAY_ELEMENTS; ++i)
	{
		CHECK(edited[i] == probe.m_Values[i]);
	}

	ImGui::DestroyContext(context);
}

// The elements behind the fourth are on a second line, and a drag there edits them.
TEST_CASE("InspectorEditsTheElementsOfTheSecondLine")
{
	ImGuiContext* context = CreateHeadlessContext();
	const ProbeTypes types = MakeProbeTypes();
	const std::vector<ui::InspectorRow> rows = MakeProbeRows(types);
	const Probe probe;

	const std::vector<ui::FieldEdit> edits = DragLastRow(rows, &probe, 1, DRAG_DISTANCE_PIXELS);

	REQUIRE(edits.size() == 1);
	REQUIRE(edits.front().m_NewBytes.size() == sizeof probe.m_Values);
	f32 edited[ARRAY_ELEMENTS] = {};
	std::memcpy(edited, edits.front().m_NewBytes.data(), sizeof edited);

	for (u32 i = 0; i < ARRAY_ELEMENTS; ++i)
	{
		if (i == FIRST_ELEMENT_OF_SECOND_LINE)
		{
			CHECK(edited[i] > probe.m_Values[i]);
		}
		else
		{
			CHECK(edited[i] == probe.m_Values[i]);
		}
	}

	ImGui::DestroyContext(context);
}

TEST_CASE("InspectorKeepsADraggedArrayElementInItsRange")
{
	constexpr f32 RANGE_MAXIMUM = 1.5f;
	ImGuiContext* context = CreateHeadlessContext();
	const ProbeTypes types = MakeProbeTypes();
	std::vector<ui::InspectorRow> rows = MakeProbeRows(types);
	rows.back().m_Maximum = RANGE_MAXIMUM;
	const Probe probe;

	const std::vector<ui::FieldEdit> edits = DragLastRow(rows, &probe, 0, DRAG_DISTANCE_PIXELS);

	REQUIRE(edits.size() == 1);
	f32 edited = 0.0f;
	std::memcpy(&edited, edits.front().m_NewBytes.data(), sizeof edited);
	CHECK(edited == RANGE_MAXIMUM);
	ImGui::DestroyContext(context);
}

// Every frame of a drag edits the field again; the caller clears its edits each frame, as the outliner and the node
// settings panel do. The rows of the edit list are reused, so a drag frame takes nothing from the heap (3 operator new per
// edited field before the list kept its rows: two byte vectors and the field path).
TEST_CASE("InspectorDragFrameDoesNotAllocate")
{
	constexpr u32 DRAG_FRAMES = 6;
	constexpr f32 DRAG_STEP_PIXELS = 8.0f;
	ImGuiContext* context = CreateHeadlessContext();
	const ProbeTypes types = MakeProbeTypes();
	const std::vector<ui::InspectorRow> rows = MakeProbeRows(types);
	const Probe probe;
	ui::FieldEdits edits;
	DrawnFrame drawn;

	for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
	{
		drawn = DrawProbeFrame(rows, &probe, edits);
	}

	ImGuiIO& io = ImGui::GetIO();
	const f32 x = drawn.m_LastItemMinimum.x + FIRST_FIELD_INSET_PIXELS;
	const f32 y = drawn.m_LastItemMinimum.y + drawn.m_LineHeight * 0.5f;
	io.AddMousePosEvent(x, y);
	DrawProbeFrame(rows, &probe, edits);
	io.AddMouseButtonEvent(LEFT_MOUSE_BUTTON, true);
	DrawProbeFrame(rows, &probe, edits);
	u64 most = 0;
	u32 editedFrames = 0;

	for (u32 frame = 1; frame <= DRAG_FRAMES; ++frame)
	{
		ui::ClearFieldEdits(edits);
		io.AddMousePosEvent(x + DRAG_STEP_PIXELS * static_cast<f32>(frame), y);
		const u64 count = DrawProbeFrame(rows, &probe, edits).m_AllocationCount;

		if (edits.m_Count > 0)
		{
			// the first edited frame adds the row of the edit list; every later one reuses it
			most = editedFrames == 0 ? most : std::max(most, count);
			++editedFrames;
		}
	}

	io.AddMouseButtonEvent(LEFT_MOUSE_BUTTON, false);
	DrawProbeFrame(rows, &probe, edits);
	// the first frames may still be under ImGui's drag threshold; the later ones all edit
	CHECK(editedFrames >= DRAG_FRAMES - 1);
	MESSAGE("inspector drag frame with one edit: ", most, " operator new (most of the frames after the first edit)");
	CHECK(most == 0);
	ImGui::DestroyContext(context);
}

// An unsigned field stops at zero; dragged as a signed number it would wrap to the largest value.
TEST_CASE("InspectorDragsAnUnsignedFieldAsUnsigned")
{
	ImGuiContext* context = CreateHeadlessContext();
	const reflect::TypeInfo unsignedType = MakeType("u32", reflect::TypeCode::U32, sizeof(u32));
	const std::vector<ui::InspectorRow> rows =
	{
		MakeRow(ui::InspectorWidget::DRAG_INT, "m_Mode", unsignedType, offsetof(Probe, m_Mode)),
	};

	const Probe probe;

	const std::vector<ui::FieldEdit> edits = DragLastRow(rows, &probe, 0, -DRAG_DISTANCE_PIXELS);

	REQUIRE(edits.size() == 1);
	u32 edited = probe.m_Mode;
	std::memcpy(&edited, edits.front().m_NewBytes.data(), sizeof edited);
	CHECK(edited == 0);
	ImGui::DestroyContext(context);
}
