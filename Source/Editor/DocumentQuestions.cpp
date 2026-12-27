// Source/Editor/DocumentQuestions.cpp
// The questions about unsaved work: overwrite, discard and recovery popups, their answers, and requests that wait for them.

#include <algorithm>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/DocumentRecovery.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/Inspector.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	constexpr const char* DISCARD_POPUP_TITLE = "Unsaved changes";
	constexpr const char* RECOVERY_POPUP_TITLE = "Recover last session";
	constexpr const char* OVERWRITE_POPUP_TITLE = "File changed";

	// The Outliner scene is lost by a quit only: a new, opened or imported document leaves it alone.
	bool IsOutlinerSceneAtStake(const editor::Workspace& workspace, editor::DiscardAction action)
	{
		return action == editor::DiscardAction::QUIT && workspace.m_OutlinerPanel.m_HasUnsavedEdits;
	}

	bool HasUnsavedWork(const editor::Workspace& workspace, editor::DiscardAction action)
	{
		const bool isDocumentModified = workspace.m_Document->IsModified();

		if (isDocumentModified)
		{
			return true;
		}

		return IsOutlinerSceneAtStake(workspace, action);
	}

	// Runs a request that was allowed: nothing is unsaved, or the user answered.
	void PerformDiscard(editor::Workspace& workspace, editor::DiscardAction action, const std::string& target)
	{
		workspace.m_DiscardAllowedRevision = workspace.m_Document->Revision();
		workspace.m_DiscardAllowedSerial = workspace.m_DocumentSerial;

		switch (action)
		{
			case editor::DiscardAction::QUIT: workspace.m_IsQuitRequested = true; break;
			case editor::DiscardAction::NEW_SCENE: workspace.m_PendingScene = target; break;
			case editor::DiscardAction::OPEN_DOCUMENT: workspace.m_FileRequest = editor::FileRequest::OPEN_DOCUMENT; break;
			case editor::DiscardAction::OPEN_RECENT_DOCUMENT: workspace.m_PendingOpenPath = target; break;
			case editor::DiscardAction::IMPORT_MATERIALX:
				workspace.m_FileRequest = editor::FileRequest::IMPORT_MATERIALX;
				break;
			case editor::DiscardAction::IMPORT_MATERIALX_FILE: workspace.m_PendingImportPath = target; break;
			case editor::DiscardAction::NONE: break;
		}
	}

	void RunPendingDiscard(editor::Workspace& workspace)
	{
		const editor::DiscardAction action = workspace.m_PendingDiscard;
		const std::string target = workspace.m_PendingDiscardTarget;
		ClearDiscardQuestion(workspace);
		PerformDiscard(workspace, action, target);
	}

	// The line of the discard question that names the file a Save writes the Outliner scene to, and the Outliner's last
	// save message (the Outliner is behind the popup).
	void DrawDiscardSceneTarget(const editor::OutlinerPanel& outliner)
	{
		if (outliner.m_ScenePath[0] == '\0')
		{
			ImGui::TextUnformatted("The scene has no file name: press Cancel and type one in the Outliner to save it.");

			return;
		}

		ImGui::PushTextWrapPos(editor::PathWrapPosition());
		ImGui::Text
		(
			editor::OutlinerWouldReplaceForeignFile(outliner)
				? "Save replaces the file %s, whose content the Outliner did not load or write."
				: "Save writes the scene to %s",
			editor::OutlinerSceneFile(outliner).c_str()
		);

		if (outliner.m_Status.starts_with("save: "))
		{
			ImGui::TextUnformatted(outliner.m_Status.c_str());
		}

		ImGui::PopTextWrapPos();
	}

	// What the user can do about the unsaved work.
	const char* DiscardQuestionText(const editor::Workspace& workspace, bool isDocumentUnsaved, bool isSaveOffered)
	{
		if (!isSaveOffered)
		{
			return "Only a material graph can be saved: Discard loses the changes of this one.";
		}

		if (workspace.m_IsDiscardWaitingForSave && isDocumentUnsaved)
		{
			return "Waiting for the save. Press Save to choose the file again.";
		}

		return workspace.m_PendingDiscard == editor::DiscardAction::QUIT ? "Save before the editor closes?"
																		 : "Save them before the document is closed?";
	}

	// Names what the offered changes belong to: an Outliner scene, a saved document or one that was never saved.
	void DrawRecoveryOfferName(const editor::RecoveryOffer& offer)
	{
		const char* path = offer.m_DocumentPath.c_str();

		if (offer.m_IsOutlinerScene)
		{
			ImGui::Text("the Outliner scene of %s", offer.m_DocumentPath.empty() ? "the built-in model" : path);

			return;
		}

		ImGui::TextUnformatted(offer.m_DocumentPath.empty() ? "a document that was never saved" : path);
	}
} // namespace

namespace editor
{
	void ClearDiscardQuestion(editor::Workspace& workspace)
	{
		workspace.m_PendingDiscard = editor::DiscardAction::NONE;
		workspace.m_PendingDiscardTarget.clear();
		workspace.m_IsDiscardWaitingForSave = false;
	}

	// Where the lines of a question or a menu item that name a file break. The window grows with its text only up to the size
	// of the main window and cuts off the rest, the end of a long path.
	f32 PathWrapPosition()
	{
		constexpr f32 WIDTH_IN_FONT_HEIGHTS = 60.0f;
		constexpr f32 WORK_AREA_SHARE = 0.9f;

		return std::min(ImGui::GetFontSize() * WIDTH_IN_FONT_HEIGHTS, ImGui::GetMainViewport()->WorkSize.x * WORK_AREA_SHARE);
	}

	// The popup that asks before a Save replaces a change another program made to the document's file.
	void DrawOverwriteQuestion(editor::Workspace& workspace)
	{
		if (!workspace.m_IsOverwriteQuestionOpen)
		{
			return;
		}

		if (!ImGui::IsPopupOpen(OVERWRITE_POPUP_TITLE))
		{
			ImGui::OpenPopup(OVERWRITE_POPUP_TITLE);
		}

		if (!ImGui::BeginPopupModal(OVERWRITE_POPUP_TITLE, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			return;
		}

		ImGui::TextUnformatted("Another program changed this file since you opened or saved it here:");
		ImGui::PushTextWrapPos(PathWrapPosition());
		ImGui::TextUnformatted(workspace.m_DocumentPath.c_str());
		ImGui::PopTextWrapPos();
		ImGui::TextUnformatted("Replace it with the open document?");
		ImGui::Spacing();

		if (ImGui::Button("Overwrite"))
		{
			editor::AnswerOverwriteQuestion(workspace, editor::OverwriteAnswer::OVERWRITE);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Overwrite");
		ui::ItemTooltip("Save the open document over the file. What the file holds now is kept beside it, with .bak added to "
						"the name (not for a document picked on Android).");

		ImGui::SameLine();

		if (ImGui::Button("Save as..."))
		{
			editor::AnswerOverwriteQuestion(workspace, editor::OverwriteAnswer::SAVE_AS);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Save as...");
		ui::ItemTooltip("Save the open document to another file and leave this one as it is.");
		ImGui::SameLine();
		const bool isCancelPressed = ImGui::Button("Cancel");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Cancel");
		ui::ItemTooltip("Write nothing; the open document keeps its unsaved changes (Escape).");

		const bool isEscapePressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);

		if (isCancelPressed || isEscapePressed)
		{
			editor::AnswerOverwriteQuestion(workspace, editor::OverwriteAnswer::CANCEL);
		}

		if (!workspace.m_IsOverwriteQuestionOpen)
		{
			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();
	}

	// The popup that asks about unsaved changes before a quit, new scene, open or import. It is not shown while the question
	// about overwriting the document's file is open.
	void DrawDiscardQuestion(editor::Workspace& workspace)
	{
		if (workspace.m_PendingDiscard == editor::DiscardAction::NONE || workspace.m_IsOverwriteQuestionOpen)
		{
			return;
		}

		if (!ImGui::IsPopupOpen(DISCARD_POPUP_TITLE))
		{
			ImGui::OpenPopup(DISCARD_POPUP_TITLE);
		}

		if (!ImGui::BeginPopupModal(DISCARD_POPUP_TITLE, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			return;
		}

		FinishDiscardAfterSave(workspace);

		if (workspace.m_PendingDiscard != editor::DiscardAction::NONE)
		{
			const bool isDocumentUnsaved = workspace.m_Document->IsModified();
			const bool isSceneUnsaved = IsOutlinerSceneAtStake(workspace, workspace.m_PendingDiscard);

			const char* unsaved = "The open document has unsaved changes.";

			if (isSceneUnsaved)
			{
				unsaved = isDocumentUnsaved
					? "The open document and the Outliner scene have unsaved changes."
											: "The Outliner scene has unsaved changes.";
			}

			ImGui::TextUnformatted(unsaved);

			if (isSceneUnsaved)
			{
				DrawDiscardSceneTarget(workspace.m_OutlinerPanel);
			}

			const bool canSaveDocument = editor::CanSaveDocument(workspace);
			const bool isSaveOffered = isSceneUnsaved || canSaveDocument;
			ImGui::TextUnformatted(DiscardQuestionText(workspace, isDocumentUnsaved, isSaveOffered));
			ImGui::Spacing();
			ImGui::BeginDisabled(!isSaveOffered);

			if (ImGui::Button("Save"))
			{
				editor::AnswerDiscardQuestion(workspace, editor::DiscardAnswer::SAVE);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Save");
			ImGui::EndDisabled();
			ui::ItemTooltip("Save the unsaved work, then carry on with what you asked for.");
			ImGui::SameLine();

			if (ImGui::Button("Discard"))
			{
				editor::AnswerDiscardQuestion(workspace, editor::DiscardAnswer::DISCARD);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Discard");
			ui::ItemTooltip("Carry on and lose the unsaved changes.");
			ImGui::SameLine();
			const bool isCancelPressed = ImGui::Button("Cancel");
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Cancel");
			ui::ItemTooltip("Keep everything open and do nothing (Escape).");

			const bool isEscapePressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);

			if (isCancelPressed || isEscapePressed)
			{
				editor::AnswerDiscardQuestion(workspace, editor::DiscardAnswer::CANCEL);
			}
		}

		if (workspace.m_PendingDiscard == editor::DiscardAction::NONE)
		{
			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();
	}

	// The modal that offers the unsaved changes an earlier run left, one autosave file at a time. The questions about
	// the open document come first.
	void DrawRecoveryQuestion(editor::Workspace& workspace)
	{
		const bool isTourQuestionOpen = workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION;

		const bool hasRecoveryOffers = !workspace.m_Autosave.m_RecoveryOffers.empty();

		const bool isDocumentQuestionOpen = workspace.m_PendingDiscard != editor::DiscardAction::NONE ||
			workspace.m_IsOverwriteQuestionOpen || isTourQuestionOpen;

		if (!hasRecoveryOffers || isDocumentQuestionOpen)
		{
			return;
		}

		// Escape counts only for an offer the user has seen: in the frame the offer opens, the same key press may have just
		// closed the question about the open document.
		const bool wasOfferShown = ImGui::IsPopupOpen(RECOVERY_POPUP_TITLE);

		if (!wasOfferShown)
		{
			ImGui::OpenPopup(RECOVERY_POPUP_TITLE);
		}

		if (!ImGui::BeginPopupModal(RECOVERY_POPUP_TITLE, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			return;
		}

		const editor::RecoveryOffer& offer = workspace.m_Autosave.m_RecoveryOffers.front();
		ImGui::TextUnformatted("The editor did not close cleanly. There are unsaved changes of:");

		ImGui::PushTextWrapPos(PathWrapPosition());
		DrawRecoveryOfferName(offer);
		ImGui::PopTextWrapPos();

		if (offer.m_IsDocumentSavedSince)
		{
			ImGui::TextUnformatted("That file was saved again since. Recover leaves it as it is.");
		}

		ImGui::Spacing();
		// The next offer opens in the place of this one: the second half of a double click does not answer it unread.
		const bool isDoubleClickEnding = ui::IsDoubleClickEnding();
		const bool isRecoverPressed = ImGui::Button("Recover") && !isDoubleClickEnding;
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Recover");
		ui::ItemTooltip
		(
			offer.m_IsOutlinerScene
				? "Show that model and open the scene in the Outliner as unsaved edits."
									: "Open the autosaved content as unsaved changes. The file changes only when you save."
		);

		ImGui::SameLine();
		const bool isDiscardPressed = ImGui::Button("Discard") && !isDoubleClickEnding;
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Discard");
		ui::ItemTooltip("Do not ask about these changes again. The autosave file stays.");

		const bool isEscapeKeyPressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		const bool isEscapePressed = wasOfferShown && isEscapeKeyPressed;
		const bool isModelNeeded = isRecoverPressed && offer.m_IsOutlinerScene;

		// Both answers change the list `offer` is in: nothing reads it from here on.
		if (isRecoverPressed)
		{
			RecoverAutosave(workspace);
			ImGui::CloseCurrentPopup();
		}
		else if (isDiscardPressed)
		{
			DiscardRecoveryOffer(workspace);
			ImGui::CloseCurrentPopup();
		}
		else if (isEscapePressed)
		{
			// Dismiss for this session; keep the recovery record for the next launch.
			workspace.m_Autosave.m_RecoveryOffers.erase(workspace.m_Autosave.m_RecoveryOffers.begin());

			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();

		if (isModelNeeded)
		{
			BringWindowToFront("Model Viewer"); // models load only while it is in view
		}
	}

	bool IsQuitUnderWay(const editor::Workspace& workspace)
	{
		return workspace.m_IsQuitRequested || workspace.m_QuitRetryFrame != NO_QUIT_RETRY;
	}

	// Takes the keyboard from the text field or the typed card value that has it; the next frame hands its text over. False
	// when nothing is being typed.
	static bool EndTextEdit(const editor::Workspace& workspace)
	{
		const ImGuiContext* const context = ImGui::GetCurrentContext();

		if (context == nullptr)
		{
			return false;
		}

		const bool isCardValueTyped = workspace.m_Canvas.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT;
		const bool isFieldActive = context->ActiveId != 0 && context->InputTextState.ID == context->ActiveId;

		if (!isCardValueTyped && !isFieldActive)
		{
			return false;
		}

		if (isCardValueTyped && context->OpenPopupStack.Size > 0)
		{
			ImGui::ClosePopupToLevel(context->OpenPopupStack.Size - 1, true);
		}

		ImGui::ClearActiveID();

		return true;
	}

	// RequestDiscard without the wait for typed text.
	static bool DecideDiscard(editor::Workspace& workspace, editor::DiscardAction action, const char* target);

	// Decides about a quit once the frame that took the typed text is drawn. It waits for one frame only, whatever has the
	// keyboard then.
	void RetryQuitAfterTextEdit(editor::Workspace& workspace)
	{
		const bool isWaiting = workspace.m_QuitRetryFrame != NO_QUIT_RETRY;
		const bool isTextTaken = ImGui::GetFrameCount() >= workspace.m_QuitRetryFrame;

		if (isWaiting && isTextTaken)
		{
			workspace.m_QuitRetryFrame = NO_QUIT_RETRY;
			DecideDiscard(workspace, editor::DiscardAction::QUIT, "");
		}
	}

	bool RequestDiscard(editor::Workspace& workspace, editor::DiscardAction action, const char* target)
	{
		const bool isUnattended = editor::IsUnattendedRun(workspace);

		if (action == editor::DiscardAction::QUIT && !isUnattended)
		{
			// Asked for twice before the next frame: the typed text has left its field and is not in the document yet.
			if (workspace.m_QuitRetryFrame != NO_QUIT_RETRY)
			{
				return false;
			}

			const bool isTextEnded = EndTextEdit(workspace);

			if (isTextEnded)
			{
				workspace.m_QuitRetryFrame = ImGui::GetFrameCount() + 1;

				return false;
			}
		}

		return DecideDiscard(workspace, action, target);
	}

	static bool DecideDiscard(editor::Workspace& workspace, editor::DiscardAction action, const char* target)
	{
		bool shouldDiscardAtOnce = editor::IsUnattendedRun(workspace);

		if (!shouldDiscardAtOnce)
		{
			shouldDiscardAtOnce = !HasUnsavedWork(workspace, action);
		}

		if (shouldDiscardAtOnce)
		{
			ClearDiscardQuestion(workspace);
			PerformDiscard(workspace, action, target);

			return true;
		}

		// An unanswered tour question gives way: two popups cannot both be asked.
		if (workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION)
		{
			AnswerSaveDecision(workspace.m_Tour, false);
			workspace.m_IsTourWaitingForSave = false;
			workspace.m_ShouldOpenTourQuestion = false;
		}

		// A second request (the window is closed while another one waits) replaces the first;
		// a chosen save stays chosen.
		workspace.m_PendingDiscard = action;
		workspace.m_PendingDiscardTarget = target;

		if (workspace.m_IsOverwriteQuestionOpen)
		{
			workspace.m_IsDiscardWaitingForSave = true; // a save is under way: its question comes first
		}

		return false;
	}

	void AnswerDiscardQuestion(editor::Workspace& workspace, editor::DiscardAnswer answer)
	{
		if (workspace.m_PendingDiscard == editor::DiscardAction::NONE)
		{
			return;
		}

		switch (answer)
		{
			case editor::DiscardAnswer::SAVE:
			{
				// The scene has a path of its own and is written at once; so is a document with a file, any other document
				// needs the host's save dialog.
				const bool isSceneAtStake = IsOutlinerSceneAtStake(workspace, workspace.m_PendingDiscard);
				bool isSceneSaved = false;

				if (isSceneAtStake)
				{
					isSceneSaved = OutlinerSave(workspace.m_OutlinerPanel);
				}

				const bool isDocumentModified = workspace.m_Document->IsModified();

				const bool shouldSaveDocument = isDocumentModified && editor::CanSaveDocument(workspace);

				if (shouldSaveDocument)
				{
					workspace.m_IsDiscardWaitingForSave = true;
					editor::SaveOpenDocument(workspace);
				}
				else if (isSceneSaved && !isDocumentModified)
				{
					// nothing is left: the request runs in the next frame
					workspace.m_IsDiscardWaitingForSave = true;
				}

				break;
			}
			case editor::DiscardAnswer::DISCARD: RunPendingDiscard(workspace); break;
			case editor::DiscardAnswer::CANCEL: ClearDiscardQuestion(workspace); break;
		}
	}

	void FinishDiscardAfterSave(editor::Workspace& workspace)
	{
		if (!workspace.m_IsDiscardWaitingForSave)
		{
			return;
		}

		const bool hasUnsavedWork = HasUnsavedWork(workspace, workspace.m_PendingDiscard);

		if (!hasUnsavedWork)
		{
			RunPendingDiscard(workspace);
		}
	}

	// Whether the document may be replaced without another question: it has not changed since the request was allowed, nothing
	// is unsaved, or the run is unattended.
	bool IsPermissionCurrent(const editor::Workspace& workspace)
	{
		bool isAllowedState = workspace.m_DocumentSerial == workspace.m_DiscardAllowedSerial;

		if (isAllowedState)
		{
			isAllowedState = workspace.m_Document->Revision() == workspace.m_DiscardAllowedRevision;
		}

		const bool isModified = workspace.m_Document->IsModified();
		const bool isUnattended = editor::IsUnattendedRun(workspace);

		return isUnattended || !isModified || isAllowedState;
	}

	bool IsReplacementStillAllowed(editor::Workspace& workspace, editor::DiscardAction action)
	{
		// A new document would drop the question, and with it the quit.
		if (workspace.m_PendingDiscard == editor::DiscardAction::QUIT)
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "File not read: the editor is asking whether to quit");

			return false;
		}

		if (IsPermissionCurrent(workspace))
		{
			return true;
		}

		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::WARN,
			"The document changed while the file dialog was open: answer again"
		);

		editor::RequestDiscard(workspace, action, "");

		return false;
	}
} // namespace editor
