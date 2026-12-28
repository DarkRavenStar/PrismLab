// Source/Editor/EditorHostCapture.cpp
// The editor host's tour recording, self-test caption, screenshots and picture sequences.

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/EditorHostParts.h"
#include "Editor/Screenshot.h"

namespace
{
	constexpr int SELF_TEST_ACTION_VIDEO_FRAMES = 45;
	constexpr int SELF_TEST_RESULT_VIDEO_FRAMES = 15;
	constexpr int SELF_TEST_HOVER_FRAMES = 45;

	// Draws the self test's caption (case name and result) and a marker at the pointer on top of the frame.
	void DrawSelfTestCaption(const editor::SelfTest& selftest, const editor_host::FrameInfo& frame)
	{
		CORE_ASSERT_MESSAGE(frame.m_SelfTest.m_Name != nullptr, "a caption needs a running case");
		ImDrawList* const draw = ImGui::GetForegroundDrawList();
		const ImGuiIO& input = ImGui::GetIO();
		const float captionWidth = std::max(100.0f, input.DisplaySize.x - 32.0f);
		draw->AddRectFilled
		(
			ImVec2(8.0f, 8.0f),
			ImVec2(input.DisplaySize.x - 8.0f, editor_host::SELF_TEST_CAPTION_HEIGHT - 2.0f),
			IM_COL32(0, 0, 0, 220),
			4.0f
		);

		const char* result = "RUNNING";

		if (frame.m_IsCaseFinished)
		{
			result = selftest.m_FailedCount == frame.m_FailedCountBefore ? "PASS" : "FAIL";
		}

		const std::string caption = std::string(result) + "  " + frame.m_SelfTest.m_Name;
		draw->AddText
		(
			ImGui::GetFont(),
			20.0f,
			ImVec2(16.0f, 14.0f),
			IM_COL32(255, 255, 255, 255),
			caption.c_str(),
			nullptr,
			captionWidth
		);

		if (input.MousePos.x >= 0.0f && input.MousePos.y >= 0.0f && input.MousePos.x < input.DisplaySize.x &&
			input.MousePos.y < input.DisplaySize.y)
		{
			const bool isPressed = input.MouseDown[0] || input.MouseDown[1] || input.MouseDown[2];
			draw->AddCircleFilled(input.MousePos, 9.0f, isPressed ? IM_COL32(255, 100, 40, 240) : IM_COL32(255, 255, 255, 220));

			draw->AddCircle(input.MousePos, 9.0f, IM_COL32(0, 0, 0, 255), 0, 2.0f);
			std::string buttons;

			if (input.MouseDown[0])
			{
				buttons += "L";
			}

			if (input.MouseDown[1])
			{
				buttons += "R";
			}

			if (input.MouseDown[2])
			{
				buttons += "M";
			}

			draw->AddText
			(
				ImVec2(input.MousePos.x + 12.0f, input.MousePos.y + 8.0f),
				IM_COL32(255, 120, 50, 255),
				buttons.c_str()
			);
		}
	}

	// Gives the file numbers of a frame that was not recorded back, so the sequence stays without gaps.
	void CancelSequenceFrame(editor_host::FrameLoop& loop, editor_host::SequenceFramePlan& plan)
	{
		loop.m_RecordedFrameCount -= static_cast<int>(plan.m_CopyCount);
		plan = {};
	}

	// Hands the pictures that native Vulkan has read back to the writer (it owns them from there) and notes a failed
	// read-back.
	void TakeVulkanSequencePictures(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		editor::VulkanUIHost& vulkanUi = host.m_Application->m_VulkanUi;
		std::vector<editor::VulkanCapturedPicture> pictures;
		editor::TakeVulkanUICapturedPictures(vulkanUi, pictures);
		const u64 start = SDL_GetPerformanceCounter();

		for (editor::VulkanCapturedPicture& picture : pictures)
		{
			const editor::VulkanFrameCaptureRequest& request = picture.m_Request;

			if (!editor::QueueSequenceSurface
				(
					loop.m_FrameSequence,
					picture.m_Pixels,
					request.m_Prefix,
					request.m_FirstNumber,
					request.m_CopyCount
				))
			{
				loop.m_HasScreenshotFailed = true;
			}
		}

		loop.m_FrameSequence.m_CallerTicks += SDL_GetPerformanceCounter() - start;

		if (editor::HasVulkanUICaptureFailed(vulkanUi))
		{
			loop.m_HasScreenshotFailed = true;
		}
	}
} // namespace

namespace editor_host
{
	// A tour recording (--tour-frames) or a --tour-play run takes its next step once the shown step has stood
	// TOUR_STEP_FRAME_INTERVAL frames with its pointer command played. Frames while the pointer acts are not counted, so a
	// tour without pointer commands steps on frames 121, 241 and so on. A pointer command that cannot find its widget
	// writes a line to the Log and the recording goes on.
	void AdvanceTourRecording(HostRun& host, FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		const bool isAdvancing = editor_host::IsTourSteppingAlone(host.m_Options, workspace.m_Options);

		if (!isAdvancing || loop.m_FrameCount <= 1)
		{
			return;
		}

		const bool isPointerIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour);

		if (!isPointerIdle)
		{
			return;
		}

		++loop.m_TourFramesSinceStep;

		if (loop.m_TourFramesSinceStep < TOUR_STEP_FRAME_INTERVAL)
		{
			return;
		}

		loop.m_TourFramesSinceStep = 0;

		// A step can end the tour, by a new document for example, or start another one, which waits for an answer about unsaved
		// changes. No step comes after that, so nothing would end the recording.
		const bool isTourStopped = workspace.m_Tour.m_Status == editor::TourStatus::IDLE ||
			workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION;

		if (isTourStopped && host.m_Options.m_TourFramePrefix != nullptr)
		{
			CORE_LOG_WARNING("tour recording failed: the tour was stopped before its last step was recorded");

			loop.m_HasScreenshotFailed = true;

			return;
		}

		if (workspace.m_Tour.m_Status != editor::TourStatus::RUNNING)
		{
			return;
		}

		if (!editor::TourNext(workspace.m_Tour, *workspace.m_Document))
		{
			CORE_LOG_WARNING("tour recording failed: %s", workspace.m_Tour.m_Error.c_str());

			loop.m_HasScreenshotFailed = true;

			return;
		}

		// which frame each step starts on, for the chapters of an encoded video
		const u32 frame = static_cast<u32>(loop.m_FrameCount);
		CORE_LOG_INFO("tour step %u at frame %u", workspace.m_Tour.m_ShownStep, frame);

		// A pointer step acts on what the step before left selected; other steps start with nothing selected.
		const editor::TourStep* step = editor::ShownTourStep(workspace.m_Tour);
		const bool isPointerStep = step != nullptr && editor::IsTourPointerCommand(step->m_Command);

		if (!isPointerStep)
		{
			ui::ClearSelection(workspace.m_Canvas);
		}
	}

	// After the frame: the self test's checks, the hover countdown and the caption.
	void FinishSelfTestFrame(HostRun& host, FrameLoop& loop, FrameInfo& frame)
	{
		CORE_ASSERT_MESSAGE(loop.m_SelfTestHoverFrames >= 0, "the hover countdown never goes below zero");

		if (host.m_Options.m_IsSelfTest && !frame.m_IsHoverFrame)
		{
			editor::SelfTestAfterFrame(loop.m_SelfTest, host.m_Application->m_Workspace);
		}

		frame.m_IsCaseFinished =
			!frame.m_IsHoverFrame && frame.m_SelfTest.m_Name != nullptr && loop.m_SelfTest.m_FrameInTest == 0;
		const ImGuiIO& io = ImGui::GetIO();

		if (frame.m_IsHoverFrame)
		{
			--loop.m_SelfTestHoverFrames;
		}
		else if (frame.m_SelfTest.m_Name != nullptr && !frame.m_IsCaseFinished &&
				 (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f) && !io.MouseDown[0] && !io.MouseDown[1] &&
				 !io.MouseDown[2])
		{
			loop.m_SelfTestHoverFrames = SELF_TEST_HOVER_FRAMES;
		}

		if (frame.m_SelfTest.m_Name != nullptr)
		{
			DrawSelfTestCaption(loop.m_SelfTest, frame);
		}
	}

	// Writes the --screenshot picture when the target frame has been rendered.
	void SaveTargetScreenshot(HostRun& host, FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;

		if (!options.m_ScreenshotPath || loop.m_FrameCount != loop.m_TargetFrameCount)
		{
			return;
		}

		const bool saved = host.m_Window.m_IsNativeVulkan
			? editor::SaveVulkanUIScreenshot(host.m_Application->m_VulkanUi, options.m_ScreenshotPath)
			: editor::SaveScreenshot(host.m_Window.m_Renderer, options.m_ScreenshotPath);

		if (saved)
		{
			std::printf
			(
				"screenshot written: %s (frame %d, %dx%d)\n",
				options.m_ScreenshotPath,
				loop.m_FrameCount,
				host.m_Window.m_Width,
				host.m_Window.m_Height
			);
		}
		else
		{
			std::printf("screenshot FAILED: %s\n", options.m_ScreenshotPath);
			loop.m_HasScreenshotFailed = true;
		}
	}

	// Decides whether this frame is recorded and which files it fills (a self test frame repeats to fit the video),
	// and takes those numbers.
	SequenceFramePlan PlanSequenceFrame(const HostRun& host, FrameLoop& loop, const FrameInfo& frame)
	{
		const editor_host::HostArguments& options = host.m_Options;
		const char* framePrefix = options.m_TourFramePrefix ? options.m_TourFramePrefix : options.m_SelfTestFramePrefix;

		if (!framePrefix || !(options.m_TourFramePrefix || frame.m_SelfTest.m_Name != nullptr))
		{
			return {};
		}

		int copies = 1;

		if (frame.m_SelfTest.m_Name != nullptr && !frame.m_IsHoverFrame)
		{
			// Repeat the rendered image, leaving the test and ImGui frame timing untouched.
			copies = std::max
			(
				1,
				(frame.m_SelfTest.m_Frame + 1) * SELF_TEST_ACTION_VIDEO_FRAMES / frame.m_SelfTest.m_FrameCount -
					frame.m_SelfTest.m_Frame * SELF_TEST_ACTION_VIDEO_FRAMES / frame.m_SelfTest.m_FrameCount
			);

			if (frame.m_IsCaseFinished)
			{
				copies += SELF_TEST_RESULT_VIDEO_FRAMES;
			}
		}

		const SequenceFramePlan plan =
		{
			.m_Prefix = framePrefix,
			.m_FirstNumber = static_cast<u32>(loop.m_RecordedFrameCount) + 1,
			.m_CopyCount = static_cast<u32>(copies),
		};

		loop.m_RecordedFrameCount += copies;

		return plan;
	}

	// Native Vulkan copies the frame inside its own command buffer, so the copy is asked for before the frame is
	// rendered; the picture reaches the writer two frames later (TakeVulkanSequencePictures). An SDL renderer reads the
	// frame back after it.
	void RequestSequenceFrame(HostRun& host, FrameLoop& loop, SequenceFramePlan& plan)
	{
		if (plan.m_CopyCount == 0 || !host.m_Window.m_IsNativeVulkan)
		{
			return;
		}

		const editor::VulkanFrameCaptureRequest request =
		{
			.m_Prefix = plan.m_Prefix,
			.m_FirstNumber = plan.m_FirstNumber,
			.m_CopyCount = plan.m_CopyCount,
		};

		if (editor::RequestVulkanUIFrameCapture(host.m_Application->m_VulkanUi, request))
		{
			plan.m_IsRequested = true;

			return;
		}

		loop.m_HasScreenshotFailed = true;
		CancelSequenceFrame(loop, plan);
	}

	// Writes this frame to the tour's or the self test's numbered picture sequence.
	void SaveSequenceFrames(HostRun& host, FrameLoop& loop, SequenceFramePlan& plan)
	{
		if (host.m_Window.m_IsNativeVulkan)
		{
			// a frame the Vulkan host skipped (a minimised window) was not copied: its numbers go back
			bool isFrameCopied = true; // nothing was requested: nothing to take back

			if (plan.m_IsRequested)
			{
				isFrameCopied = editor::EndVulkanUIFrameCapture(host.m_Application->m_VulkanUi);
			}

			if (!isFrameCopied)
			{
				CancelSequenceFrame(loop, plan);
			}

			TakeVulkanSequencePictures(host, loop);

			return;
		}

		if (plan.m_CopyCount == 0)
		{
			return;
		}

		// One read-back per frame; the copies share one PNG encoded on a job (FrameSequence.h).
		if (!editor::QueueSequenceFrame
			(
				loop.m_FrameSequence,
				host.m_Window.m_Renderer,
				plan.m_Prefix,
				plan.m_FirstNumber,
				plan.m_CopyCount
			))
		{
			loop.m_HasScreenshotFailed = true;
		}
	}

	// After the last frame: waits for the copies still on the GPU (on their frames' fences) and hands them to the writer.
	void FinishVulkanSequencePictures(HostRun& host, FrameLoop& loop)
	{
		if (!host.m_Window.m_IsNativeVulkan)
		{
			return;
		}

		editor::FlushVulkanUICaptures(host.m_Application->m_VulkanUi);
		TakeVulkanSequencePictures(host, loop);
	}
} // namespace editor_host
