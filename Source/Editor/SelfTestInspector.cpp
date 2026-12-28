// Source/Editor/SelfTestInspector.cpp
// Self test cases of value editing: fields on the node cards, colours, resets and input in the Inspector.

#include <cstring>
#include <string>

#include "imgui.h"

#include "Editor/Document.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/SelfTestParts.h"
#include "UI/Canvas.h"

namespace
{
	constexpr f32 FIELD_DRAG_X_PIXELS = 100.0f;
	constexpr f32 FINE_FIELD_DRAG_Y_PIXELS = 60.0f; // the fine drag also moves down, to prove it starts no box select
	// Where the field drags start, as a fraction of the Mix Color card width (see ValueFieldPoint)
	constexpr f32 MIX_FACTOR_FIELD_FRACTION = 0.75f; // on the factor field, right of its label
	constexpr f32 FINE_DRAG_FIELD_FRACTION = 0.85f; // further right on the same field

	// Remembers the Mix Color factor (an unlinked float input) and where its field is.
	void RememberMixFactor(editor::self_test::TestContext& context, f32 widthFraction)
	{
		context.m_Case.m_Socket = InputSocket(context, context.m_Nodes.m_Mix, 0);
		context.m_Case.m_Value = SocketValue(context, context.m_Case.m_Socket);
		context.m_Case.m_NodePosition = context.m_Workspace.m_Document->View().m_Nodes[context.m_Nodes.m_Mix].m_Position;
		context.m_Case.m_From = ValueFieldPoint(context, context.m_Nodes.m_Mix, 0, widthFraction);
	}

	// The value moved by `change`, the node stayed, and one undo brings the old value back.
	bool IsOneFieldDrag(editor::self_test::TestContext& context, f32 change)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const editor::SelfTestCaseMemory& before = context.m_Case;
		const bool isChanged =
			editor::self_test::IsNear(SocketValue(context, before.m_Socket), before.m_Value + change, 0.011f * change);

		const bool isNodeStill = document.View().m_Nodes[context.m_Nodes.m_Mix].m_Position == before.m_NodePosition;
		const bool isLabelled = std::string(document.UndoLabel()) == "Edit value";

		if (!isLabelled)
		{
			return false;
		}

		document.Undo();

		const f32 restoredValue = SocketValue(context, before.m_Socket);

		return isChanged && isNodeStill && restoredValue == before.m_Value;
	}

	// Double-click the factor field, type `text`, then press `lastKey`.
	void TypeIntoMixFactor(
		editor::self_test::TestContext& context,
		i32 caseFrame,
		f32 widthFraction,
		const char* text,
		ImGuiKey lastKey
	)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			RememberMixFactor(context, widthFraction);
			MoveMouse(context, context.m_Case.m_From);
		}

		const i32 clickFrame = caseFrame - editor::self_test::DOUBLE_CLICK_FRAME;

		if (clickFrame >= 0 && clickFrame < 4)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, clickFrame % 2 == 0);
		}

		if (caseFrame == editor::self_test::TYPING_FRAME)
		{
			context.m_Io.AddInputCharactersUTF8(text);
		}

		if (caseFrame >= editor::self_test::TYPING_FRAME + 2)
		{
			TapKey(context, caseFrame - (editor::self_test::TYPING_FRAME + 2), lastKey);
		}
	}

	constexpr u32 PRINCIPLED_IOR_INPUT = 3;
	constexpr u32 PRINCIPLED_EMISSION_INPUT = 5;
	constexpr f32 COLOR_SWATCH_FIELD_FRACTION = ui::VALUE_FIELD_LEFT_FRACTION + 0.08f; // on the swatch
	constexpr f32 COLOR_PICKER_CLICK_OFFSET_X = 90.0f;
	constexpr f32 COLOR_PICKER_CLICK_OFFSET_Y = 60.0f;

	constexpr ui::ColorRGBA CHANGED_EMISSION =
	{
		.r = 1.0f,
		.g = 0.0f,
		.b = 0.0f,
		.a = 1.0f,
	};

	template <editor::self_test::InspectorInputCase CASE>
	constexpr u32 InspectorComponent()
	{
		switch (CASE)
		{
			case editor::self_test::InspectorInputCase::VECTOR_Y: return 1;
			case editor::self_test::InspectorInputCase::VECTOR_Z: return 2;
			default: return 0;
		}
	}

	constexpr f32 CHANGED_FACTOR = 0.9f;

	// The changed factor went back to the default (0.5, also the scene's value) as one step; leaves the scene as it was.
	bool IsFactorReset(editor::self_test::TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const u32 socket = context.m_Case.m_Socket;
		const f32 factorValue = SocketValue(context, socket);
		const bool isResetLabel = std::string(document.UndoLabel()) == "Reset to default";
		const bool isDefault = factorValue == 0.5f && isResetLabel;

		if (!isDefault)
		{
			return false;
		}

		document.Undo();
		const bool isUndone = SocketValue(context, socket) == CHANGED_FACTOR;
		document.Undo(); // the change the case made

		const f32 restoredValue = SocketValue(context, socket);

		return isUndone && restoredValue == context.m_Case.m_Value;
	}
} // namespace

namespace editor::self_test
{
	void PreFieldDrag(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			RememberMixFactor(context, MIX_FACTOR_FIELD_FRACTION);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = FIELD_DRAG_X_PIXELS, .y = 0.0f };
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostFieldDrag(TestContext& context)
	{
		return IsOneFieldDrag(context, FIELD_DRAG_X_PIXELS * 0.005f);
	}

	// Shift held, and a drag that also moves down: finer steps, no box select.
	void PreFineFieldDrag(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			RememberMixFactor(context, FINE_DRAG_FIELD_FRACTION);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = FIELD_DRAG_X_PIXELS, .y = FINE_FIELD_DRAG_Y_PIXELS };
			context.m_Workspace.m_Canvas.m_IsNodeSelected.Set(context.m_Nodes.m_Principled);
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}

		if (caseFrame == 2 + DRAG_FRAMES)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
		}
	}

	bool PostFineFieldDrag(TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		// The press selects the node whose value it changes; with Shift it joins the selection instead of replacing it.
		const u32 selectedCount = ui::SelectedNodeCount(canvas);
		const bool isNodeAdded = selectedCount == 2 &&
			canvas.m_IsNodeSelected[context.m_Nodes.m_Principled] != 0 &&
			canvas.m_IsNodeSelected[context.m_Nodes.m_Mix] != 0;
		const bool isOneFieldDrag = IsOneFieldDrag(context, FIELD_DRAG_X_PIXELS * 0.0005f);

		return isOneFieldDrag && isNodeAdded;
	}

	void PreTypedValue(TestContext& context, i32 caseFrame)
	{
		TypeIntoMixFactor(context, caseFrame, 0.6f, "0.25", ImGuiKey_Enter);
	}

	bool PostTypedValue(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;

		if (!IsNear(SocketValue(context, context.m_Case.m_Socket), 0.25f, 0.0001f))
		{
			return false;
		}

		document.Undo();

		const f32 restoredValue = SocketValue(context, context.m_Case.m_Socket);
		const bool isPopupOpen = IsAnyPopupOpen();

		return restoredValue == context.m_Case.m_Value && !isPopupOpen;
	}

	void PreBoolClick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			const ui::Vec2 center = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, CanvasCenter(context));

			context.m_Case.m_Node = context.m_Workspace.m_Document->AddNode
			(
				editor::FindNodeType("Boolean Math"),
				center - ui::Vec2{ .x = 120.0f, .y = 40.0f }
			);
		}

		if (caseFrame == 3)
		{
			context.m_Case.m_Socket = InputSocket(context, context.m_Case.m_Node, 0);
			context.m_Case.m_Value = SocketValue(context, context.m_Case.m_Socket);
			context.m_Case.m_From = ValueFieldPoint(context, context.m_Case.m_Node, 0, 0.7f);
		}

		if (caseFrame >= 3)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostBoolClick(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const f32 toggled = context.m_Case.m_Value > 0.5f ? 0.0f : 1.0f;
		const bool isToggled = SocketValue(context, context.m_Case.m_Socket) == toggled;

		if (isToggled)
		{
			document.Undo();
		}

		const bool isRestored = SocketValue(context, context.m_Case.m_Socket) == context.m_Case.m_Value;
		document.Undo(); // the added node

		return isToggled && isRestored;
	}

	void PreTypedEscape(TestContext& context, i32 caseFrame)
	{
		TypeIntoMixFactor(context, caseFrame, 0.9f, "9", ImGuiKey_Escape);

		if (caseFrame == TYPING_FRAME)
		{
			context.m_Case.m_HasSeenPopup =
				context.m_Workspace.m_Canvas.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT &&
				IsAnyPopupOpen();
		}
	}

	bool PostTypedEscape(TestContext& context)
	{
		if (!context.m_Case.m_HasSeenPopup)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const f32 currentValue = SocketValue(context, context.m_Case.m_Socket);

		if (currentValue != context.m_Case.m_Value)
		{
			return false;
		}

		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		return canvas.m_ValueEdit.m_Type == ui::ValueEditType::NONE;
	}

	// Click the Emission colour of the Principled node, click inside the picker that opens, close it with Escape.
	void PreColorPick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Case.m_Socket = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT);

			context.m_Case.m_Color = context.m_Workspace.m_Document->View().m_Sockets[context.m_Case.m_Socket].m_Color;
			context.m_Case.m_From =
				ValueFieldPoint(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT, COLOR_SWATCH_FIELD_FRACTION);
		}

		if (caseFrame >= 1)
		{
			Click(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From);
		}

		if (caseFrame == 7)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			context.m_Case.m_HasSeenPopup = canvas.m_ValueEdit.m_Type == ui::ValueEditType::COLOR_PICKER && IsAnyPopupOpen();

			const ui::Rect field = ui::ValueFieldRect(canvas, context.m_Case.m_Socket);
			// Inside the saturation and value square of the picker, which opens under the field.
			context.m_Case.m_To = ToScreen(context, { .x = field.min.x, .y = field.max.y }) +
				ui::Vec2{ .x = COLOR_PICKER_CLICK_OFFSET_X, .y = COLOR_PICKER_CLICK_OFFSET_Y };
		}

		if (caseFrame >= 7)
		{
			Click(context, caseFrame - 7, ImGuiMouseButton_Left, context.m_Case.m_To);
		}

		if (caseFrame >= 12)
		{
			TapKey(context, caseFrame - 12, ImGuiKey_Escape);
		}
	}

	bool PostColorPick(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const u32 socket = context.m_Case.m_Socket;
		const bool isPicked = document.View().m_Sockets[socket].m_Color != context.m_Case.m_Color;

		if (isPicked)
		{
			document.Undo();
		}

		if (!context.m_Case.m_HasSeenPopup || !isPicked)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const ui::ColorRGBA restoredColor = document.View().m_Sockets[socket].m_Color;

		return restoredColor == context.m_Case.m_Color;
	}

	template <InspectorInputCase CASE>
	void PreInspectorInput(TestContext& context, i32 caseFrame)
	{
		editor::Workspace& workspace = context.m_Workspace;

		if (caseFrame == 0)
		{
			if constexpr (CASE == InspectorInputCase::FLOAT)
			{
				context.m_Case.m_Node = context.m_Nodes.m_Mix;
			}
			else
			{
				const char* type = CASE == InspectorInputCase::INTEGER ? "Integer"
					: CASE == InspectorInputCase::BOOLEAN              ? "Boolean Math"
																	   : "Vector Math";
				context.m_Case.m_Node = workspace.m_Document->AddNode(editor::FindNodeType(type), { .x = 800.0f, .y = 800.0f });
			}

			ImGui::SetWindowFocus("Inspector");
		}

		if (caseFrame == 2)
		{
			SelectNodes(context, { context.m_Case.m_Node });
			context.m_Case.m_Socket = InputSocket(context, context.m_Case.m_Node, 0);
			const ui::SocketRow socket = workspace.m_Document->View().m_Sockets[context.m_Case.m_Socket];

			if constexpr (CASE == InspectorInputCase::VECTOR_X || CASE == InspectorInputCase::VECTOR_Y ||
						  CASE == InspectorInputCase::VECTOR_Z)
			{
				context.m_Case.m_Value = socket.m_Vector[InspectorComponent<CASE>()];
			}
			else
			{
				context.m_Case.m_Value = socket.m_Value;
			}

			workspace.m_Probe->m_InspectorSocket = context.m_Case.m_Socket;
			workspace.m_Probe->m_InspectorComponent = InspectorComponent<CASE>();
			workspace.m_Probe->m_InspectorSocketRect = {};
		}

		if (caseFrame == 6)
		{
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_InspectorSocketRect);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = 80.0f, .y = 0.0f };
		}

		if (caseFrame >= 6)
		{
			if constexpr (CASE == InspectorInputCase::BOOLEAN)
			{
				Click(context, caseFrame - 6, ImGuiMouseButton_Left, context.m_Case.m_From);
			}
			else
			{
				Drag(context, caseFrame - 6, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
			}
		}
	}

	template <InspectorInputCase CASE>
	bool PostInspectorInput(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const ui::SocketRow socket = document.View().m_Sockets[context.m_Case.m_Socket];
		f32 value = socket.m_Value;

		if constexpr (CASE == InspectorInputCase::VECTOR_X || CASE == InspectorInputCase::VECTOR_Y ||
					  CASE == InspectorInputCase::VECTOR_Z)
		{
			value = socket.m_Vector[InspectorComponent<CASE>()];
		}
		const bool isChanged = value != context.m_Case.m_Value;

		if (isChanged)
		{
			document.Undo();
		}

		const ui::SocketRow restored = document.View().m_Sockets[context.m_Case.m_Socket];
		f32 restoredValue = restored.m_Value;

		if constexpr (CASE == InspectorInputCase::VECTOR_X || CASE == InspectorInputCase::VECTOR_Y ||
					  CASE == InspectorInputCase::VECTOR_Z)
		{
			restoredValue = restored.m_Vector[InspectorComponent<CASE>()];
		}
		const bool isRestored = restoredValue == context.m_Case.m_Value;

		if constexpr (CASE != InspectorInputCase::FLOAT)
		{
			document.Undo();
		}
		context.m_Workspace.m_Probe->m_InspectorSocket = ui::INVALID_INDEX;
		ImGui::SetWindowFocus("Graph");

		return isChanged && isRestored;
	}

	const editor::ResetButtonRect* FindResetButton(const TestContext& context, u32 socket)
	{
		for (const editor::ResetButtonRect& button : context.m_Probe.m_ResetButtonRects)
		{
			if (button.m_Socket == socket)
			{
				return &button;
			}
		}

		return nullptr;
	}

	void ChangeMixFactor(TestContext& context)
	{
		context.m_Case.m_Socket = InputSocket(context, context.m_Nodes.m_Mix, 0);
		context.m_Case.m_Value = SocketValue(context, context.m_Case.m_Socket);
		context.m_Workspace.m_Document->SetSocketValue(context.m_Case.m_Socket, CHANGED_FACTOR);
		context.m_Workspace.m_Document->EndCoalescing();
	}

	void PreInspectorReset(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			ChangeMixFactor(context);
			SelectNodes(context, { context.m_Nodes.m_Mix });
		}

		if (caseFrame == 5)
		{
			const editor::ResetButtonRect* button = FindResetButton(context, context.m_Case.m_Socket);
			context.m_Case.m_From = button ? ui::RectCenter(button->m_Rect) : ui::Vec2{};
		}

		if (caseFrame >= 5)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostInspectorReset(TestContext& context)
	{
		return IsFactorReset(context);
	}

	// Changes IOR and Emission, two inputs that no earlier case links (a linked input is not reset).
	void PreResetAll(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			editor::IDocument& document = *context.m_Workspace.m_Document;
			const u32 ior = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_IOR_INPUT);
			const u32 emission = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT);

			context.m_Case.m_Value = SocketValue(context, ior);
			context.m_Case.m_Color = document.View().m_Sockets[emission].m_Color;
			document.SetSocketValue(ior, 2.0f);
			document.EndCoalescing();
			document.SetSocketColor(emission, CHANGED_EMISSION);
			document.EndCoalescing();
			SelectNodes(context, { context.m_Nodes.m_Principled });
		}

		if (caseFrame == 5)
		{
			const editor::ResetButtonRect* button = FindResetButton(context, ui::INVALID_INDEX);
			context.m_Case.m_From = button ? ui::RectCenter(button->m_Rect) : ui::Vec2{};
		}

		if (caseFrame >= 5)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostResetAll(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const u32 ior = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_IOR_INPUT);
		const u32 emission = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT);
		const f32 defaultedIor = SocketValue(context, ior);
		const ui::ColorRGBA defaultedEmission = document.View().m_Sockets[emission].m_Color;
		const bool isResetLabel = std::string(document.UndoLabel()) == "Reset to default";
		const ui::ColorRGBA defaultEmission =
		{
			.r = 0.0f,
			.g = 0.0f,
			.b = 0.0f,
			.a = 1.0f,
		};

		const bool isDefault = defaultedIor == 1.45f && defaultedEmission == defaultEmission && isResetLabel;

		if (!isDefault)
		{
			return false;
		}

		document.Undo(); // one step brings both back
		const f32 undoneIor = SocketValue(context, ior);
		const ui::ColorRGBA undoneEmission = document.View().m_Sockets[emission].m_Color;
		const bool isUndone = undoneIor == 2.0f && undoneEmission == CHANGED_EMISSION;
		document.Undo();
		document.Undo();

		if (!isUndone)
		{
			return false;
		}

		const f32 restoredIor = SocketValue(context, ior);

		if (restoredIor != context.m_Case.m_Value)
		{
			return false;
		}

		const ui::ColorRGBA restoredEmission = document.View().m_Sockets[emission].m_Color;

		return restoredEmission == context.m_Case.m_Color;
	}

	// Right-click the changed factor field, then click "Reset to default" in the menu.
	void PreMenuReset(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			ChangeMixFactor(context);
		}

		if (caseFrame == 3)
		{
			context.m_Case.m_From = ValueFieldPoint(context, context.m_Nodes.m_Mix, 0, MIX_FACTOR_FIELD_FRACTION);
		}

		if (caseFrame >= 3 && caseFrame < 6)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Right, context.m_Case.m_From);
		}

		if (caseFrame == 10)
		{
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ContextResetRect);
		}

		if (caseFrame >= 10)
		{
			Click(context, caseFrame - 10, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	bool PostMenuReset(TestContext& context)
	{
		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const bool isFactorReset = IsFactorReset(context);

		return isFactorReset;
	}

	void PreMenuResetAll(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			context.m_Workspace.m_Probe->m_ContextItemLabel = "Reset all inputs";
			context.m_Workspace.m_Probe->m_ContextItemRect = {};
		}

		if (caseFrame < 10)
		{
			PreMenuReset(context, caseFrame);
		}

		if (caseFrame == 10)
		{
			context.m_Case.m_HasSeenPopup = IsAnyPopupOpen();
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ContextItemRect);
		}

		if (caseFrame >= 10 && caseFrame < 13)
		{
			Click(context, caseFrame - 10, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	bool PostMenuResetAll(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		workspace.m_Probe->m_ContextItemLabel = nullptr;

		if (!context.m_Case.m_HasSeenPopup)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const bool isFactorReset = IsFactorReset(context);

		return isFactorReset;
	}

	// The case table in SelfTest.cpp uses these.
	template void PreInspectorInput<InspectorInputCase::FLOAT>(TestContext& context, i32 caseFrame);
	template void PreInspectorInput<InspectorInputCase::INTEGER>(TestContext& context, i32 caseFrame);
	template void PreInspectorInput<InspectorInputCase::BOOLEAN>(TestContext& context, i32 caseFrame);
	template void PreInspectorInput<InspectorInputCase::VECTOR_X>(TestContext& context, i32 caseFrame);
	template void PreInspectorInput<InspectorInputCase::VECTOR_Y>(TestContext& context, i32 caseFrame);
	template void PreInspectorInput<InspectorInputCase::VECTOR_Z>(TestContext& context, i32 caseFrame);
	template bool PostInspectorInput<InspectorInputCase::FLOAT>(TestContext& context);
	template bool PostInspectorInput<InspectorInputCase::INTEGER>(TestContext& context);
	template bool PostInspectorInput<InspectorInputCase::BOOLEAN>(TestContext& context);
	template bool PostInspectorInput<InspectorInputCase::VECTOR_X>(TestContext& context);
	template bool PostInspectorInput<InspectorInputCase::VECTOR_Y>(TestContext& context);
	template bool PostInspectorInput<InspectorInputCase::VECTOR_Z>(TestContext& context);
} // namespace editor::self_test
