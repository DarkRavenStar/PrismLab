// Engine/Ui/Tests/InspectorAllocationTests.cpp
// The inspector headless (one ImGui context, no backend): a frame without an edit takes nothing from the global heap, and an
// edit carries the whole field, also the elements behind the ones its widget shows.
// Its own executable, because it replaces the global operator new to count. ImGui allocates through the C runtime, so only
// the containers of the inspector itself are counted.
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Ui/Inspector.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 640.0f;
	constexpr f32 DISPLAY_HEIGHT = 480.0f;
	constexpr u32 WARM_UP_FRAMES = 3; // a new window sizes itself on its first frames
	constexpr u32 COUNTED_FRAMES = 3;
	constexpr u32 ARRAY_ELEMENTS = 6; // two more than one row of drag fields shows
	constexpr f32 FIRST_FIELD_INSET_PIXELS = 8.0f; // from the left edge of a drag row: inside its first field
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
			MakeRow(ui::InspectorWidget::DRAG_FLOAT, "m_Ratio", types.m_Float, offsetof(Probe, m_Ratio)),
			MakeRow(ui::InspectorWidget::DRAG_INT, "m_Count", types.m_Integer, offsetof(Probe, m_Count)),
			MakeRow(ui::InspectorWidget::COMBO, "m_Mode", types.m_Mode, offsetof(Probe, m_Mode)),
			MakeRow(ui::InspectorWidget::DRAG_FLOAT_ARRAY, "m_Values", types.m_Float, offsetof(Probe, m_Values)),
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
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height); // no renderer backend: the atlas is built here
		return context;
	}

	struct DrawnFrame
	{
		u64 m_AllocationCount = 0; // inside DrawInspector
		ImVec2 m_LastItemMinimum;
		ImVec2 m_LastItemMaximum;
	};

	DrawnFrame DrawProbeFrame(
		const std::vector<ui::InspectorRow>& rows,
		const Probe& probe,
		std::vector<ui::FieldEdit>& edits
	)
	{
		DrawnFrame frame;
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
		ImGui::Begin("Inspector");
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		ui::DrawInspector(rows, &probe, 0, edits);
		g_HeapCounter.m_IsCounting.store(false);
		frame.m_AllocationCount = g_HeapCounter.m_Count.load();
		frame.m_LastItemMinimum = ImGui::GetItemRectMin();
		frame.m_LastItemMaximum = ImGui::GetItemRectMax();
		ImGui::End();
		ImGui::Render();
		return frame;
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
	std::vector<ui::FieldEdit> edits;

	for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
	{
		DrawProbeFrame(rows, probe, edits);
	}

	for (u32 frame = 0; frame < COUNTED_FRAMES; ++frame)
	{
		CHECK(DrawProbeFrame(rows, probe, edits).m_AllocationCount == 0);
	}
	CHECK(edits.empty());
	ImGui::DestroyContext(context);
}

TEST_CASE("InspectorEditCarriesTheWholeField")
{
	ImGuiContext* context = CreateHeadlessContext();
	const ProbeTypes types = MakeProbeTypes();
	const std::vector<ui::InspectorRow> rows = MakeProbeRows(types);
	const Probe probe;
	std::vector<ui::FieldEdit> edits;
	DrawnFrame drawn;

	for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
	{
		drawn = DrawProbeFrame(rows, probe, edits);
	}

	// Hover, press and drag the first field of the array row.
	ImGuiIO& io = ImGui::GetIO();
	const f32 x = drawn.m_LastItemMinimum.x + FIRST_FIELD_INSET_PIXELS;
	const f32 y = (drawn.m_LastItemMinimum.y + drawn.m_LastItemMaximum.y) * 0.5f;
	io.AddMousePosEvent(x, y);
	DrawProbeFrame(rows, probe, edits);
	io.AddMouseButtonEvent(LEFT_MOUSE_BUTTON, true);
	DrawProbeFrame(rows, probe, edits);
	REQUIRE(edits.empty());
	io.AddMousePosEvent(x + DRAG_DISTANCE_PIXELS, y);
	DrawProbeFrame(rows, probe, edits);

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
