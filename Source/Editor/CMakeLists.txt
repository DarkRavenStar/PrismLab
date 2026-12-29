# Source/Editor/CMakeLists.txt
# prismlab_editor_lib: editor code testable without a window (theme, catalogue, mock document, scenes, workspace). PrismLabEditor: the SDL3 + ImGui host executable
# (the name avoids words such as setup or install, which make Windows treat an executable as an installer).
add_library(prismlab_editor_lib STATIC Document.cpp MockNodeTypes.cpp MockDocument.cpp DocumentTables.cpp GraphDocument.cpp NavigationSelection.cpp DemoScenes.cpp NodeSettingsInspector.cpp NodeFieldEdit.cpp NodeClipboard.cpp PrivateClipboard.cpp DocumentFile.cpp DocumentSave.cpp DocumentRecovery.cpp SceneRecovery.cpp FileHandling.cpp Settings.cpp MaterialDocument.cpp MaterialXFile.cpp FrameGraphPanel.cpp PerformancePanel.cpp StressPanel.cpp ModelViewerPanel.cpp ModelLoad.cpp Workspace.cpp WorkspaceMenus.cpp NodeLibraryPanel.cpp InspectorPanel.cpp ViewportPanel.cpp GraphPanel.cpp NodeSearch.cpp CommandPalette.cpp TourOverlay.cpp DocumentQuestions.cpp TouchGestures.cpp TouchpadWheel.cpp OutlinerPanel.cpp HistoryPanel.cpp Tour.cpp TourPointer.cpp Shortcuts.cpp UIScale.cpp FrameCapturePixels.cpp ViewerLighting.cpp)
add_library(prismlab::editor ALIAS prismlab_editor_lib)
target_include_directories(prismlab_editor_lib PUBLIC ..)
target_link_libraries(prismlab_editor_lib PUBLIC prismlab::app engine::ui engine::graph engine::undo engine::reflect engine::platform prismlab::material prismlab::render_core prismlab::render_import prismlab::scene imgui)
engine_target_warnings(prismlab_editor_lib)
# The inspector, the command line, the settings and document files and the tours are generated from these reflected types.
metagen_target(prismlab_editor_lib HEADERS NodeSettings.h AppOptions.h Settings.h DocumentFile.h DocumentRecovery.h Tour.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
# The debugger view of the widget table and the tour pointer (Editor.natvis): an INTERFACE link option (/NATVIS) reaches every
# executable that links prismlab::editor (engine_target_natvis in Cmake/EngineUtil.cmake).
engine_target_natvis(prismlab_editor_lib "${CMAKE_CURRENT_SOURCE_DIR}/Editor.natvis")

# --selftest and the --demo scripts (SelfTest*.cpp, scripted input) are test code: a release build leaves them out
# (ENGINE_EDITOR_SELFTEST=OFF) and links SelfTestDisabled.cpp, whose stubs make the editor refuse --selftest and every demo.
# The default stays ON because every configure preset (and the Android and OpenHarmony/HarmonyOS device builds that run the scripted
# demos) needs it; the desktop release package turns it OFF itself (EDITOR_OPTIONS in Tools/PackageRelease.py).
option(ENGINE_EDITOR_SELFTEST "Build --selftest and --demo into PrismLabEditor" ON)
if(ENGINE_EDITOR_SELFTEST)
    set(PRISMLAB_SELFTEST_SOURCES SelfTest.cpp SelfTestInput.cpp SelfTestCanvas.cpp SelfTestSelection.cpp SelfTestInspector.cpp SelfTestOutliner.cpp SelfTestCommands.cpp)
else()
    set(PRISMLAB_SELFTEST_SOURCES SelfTestDisabled.cpp)
endif()
set(
    PRISMLAB_EDITOR_HOST_SOURCES
    EditorHost.cpp EditorHostFrameLoop.cpp EditorHostWindow.cpp EditorHostDevice.cpp EditorHostEvents.cpp EditorHostPictures.cpp EditorHostCapture.cpp EditorHostPerformance.cpp
)

if(ANDROID OR PRISMLAB_OHOS_APP)
    # The SDL host of the app package loads libmain.so and calls SDL_main (main() with SDL_main.h).
    add_library(PrismLabEditor SHARED Main.cpp ${PRISMLAB_EDITOR_HOST_SOURCES} EditorArguments.cpp EditorInput.cpp LifecycleWatch.cpp FrameSequence.cpp Screenshot.cpp ${PRISMLAB_SELFTEST_SOURCES} MSDFTextHost.cpp MSDFTextVulkan.cpp EditorGPU.cpp StressGPU.cpp ModelViewerGPU.cpp VulkanUIHost.cpp VulkanPreRotation.cpp VulkanImGuiPipeline.cpp VulkanCanvas.cpp)
    set_target_properties(PrismLabEditor PROPERTIES OUTPUT_NAME main)
else()
    add_executable(PrismLabEditor Main.cpp ${PRISMLAB_EDITOR_HOST_SOURCES} EditorArguments.cpp EditorInput.cpp LifecycleWatch.cpp FrameSequence.cpp Screenshot.cpp ${PRISMLAB_SELFTEST_SOURCES} MSDFTextHost.cpp MSDFTextVulkan.cpp EditorGPU.cpp StressGPU.cpp ModelViewerGPU.cpp VulkanUIHost.cpp VulkanPreRotation.cpp VulkanImGuiPipeline.cpp VulkanCanvas.cpp)
endif()
# Vulkan create-info structs are filled with designated initializers that leave pNext and other fields zero on purpose;
# GCC and clang -Wextra would flag every one of them (same rule as Source/Render/CMakeLists.txt).
set_source_files_properties(
    MSDFTextVulkan.cpp VulkanUIHost.cpp VulkanPreRotation.cpp VulkanImGuiPipeline.cpp VulkanCanvas.cpp
    PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:Clang,GNU>:-Wno-missing-field-initializers>"
)
if(NOT ANDROID AND NOT PRISMLAB_OHOS_APP)
    add_executable(PrismLabPreviewCache PreviewCacheTool.cpp)
    target_link_libraries(PrismLabPreviewCache PRIVATE prismlab::editor prismlab::render_gpu)
    engine_target_warnings(PrismLabPreviewCache)
    engine_embed_manifest(PrismLabPreviewCache)
endif()
if(WIN32)
    target_sources(PrismLabEditor PRIVATE WindowsTouchpad.cpp)
endif()
# EditorGPU.cpp creates the editor's GPU device (render::CreateDevice of prismlab::render_gpu, layer 6), and StressGPU.cpp and
# ModelViewerGPU.cpp draw on it, so they belong to the host that links render_gpu, not to prismlab_editor_lib (layer 7, linked
# by the window-free tests with render_core only).
if(PRISMLAB_OHOS_APP)
    target_compile_definitions(PrismLabEditor PRIVATE PRISMLAB_OHOS_APP)
endif()
target_link_libraries(PrismLabEditor PRIVATE prismlab::editor prismlab::render_gpu prismlab_vulkan_thirdparty engine::profile engine::jobs engine::platform imgui ${PRISMLAB_SDL_TARGET})
engine_target_warnings(PrismLabEditor)
target_compile_definitions(PrismLabEditor PRIVATE PRISMLAB_EDITOR_SELFTEST=$<BOOL:${ENGINE_EDITOR_SELFTEST}>)
if(PRISMLAB_OHOS_APP)
    # The package takes the fonts and tours from beside the library.
    add_custom_command(TARGET PrismLabEditor POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/ThirdParty/fonts" "$<TARGET_FILE_DIR:PrismLabEditor>/Fonts"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/Tours" "$<TARGET_FILE_DIR:PrismLabEditor>/Tours")
elseif(NOT ANDROID)
    # Bundled fonts (ThirdParty/fonts, SIL OFL) next to the executable: the editor reads <exe folder>/Fonts/.
    add_custom_command(TARGET PrismLabEditor POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/ThirdParty/fonts" "$<TARGET_FILE_DIR:PrismLabEditor>/Fonts"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/Tours" "$<TARGET_FILE_DIR:PrismLabEditor>/Tours"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/Examples" "$<TARGET_FILE_DIR:PrismLabEditor>/Examples")
    engine_embed_manifest(PrismLabEditor)
    add_test(NAME prismlab_editor_smoke COMMAND PrismLabEditor --smoke)
    # One headless smoke run per demo scene; the screenshot test also proves the PNG path works.
    if(ENGINE_EDITOR_SELFTEST)
        add_test(NAME prismlab_editor_selftest COMMAND PrismLabEditor --selftest --scene material)
    endif()
    # --perf-hud: the flag parses and the Performance HUD draws over a headless run.
    add_test(NAME prismlab_editor_smoke_perf_hud COMMAND PrismLabEditor --smoke --perf-hud --ui-scale 2)
    foreach(scene material stress showcase empty)
        add_test(NAME prismlab_editor_smoke_${scene} COMMAND PrismLabEditor --smoke --scene ${scene})
    endforeach()
    # The GPU renderer (crisp MSDF canvas text) headless: hidden window, per GPU backend; exit code 77 = skipped (no such GPU).
    foreach(backend direct3d12 vulkan)
        add_test(NAME prismlab_editor_screenshot_gpu_${backend}
                 COMMAND PrismLabEditor --screenshot ${CMAKE_BINARY_DIR}/smoke_screenshot_gpu_${backend}.png --after 6 --scene material --size 960x600 --renderer gpu)
        set_tests_properties(prismlab_editor_screenshot_gpu_${backend} PROPERTIES
            ENVIRONMENT "SDL_GPU_DRIVER=${backend}" SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK gpu)  # the lock: one GPU device at a time, and Check.py counts these skips for --require gpu
    endforeach()
    add_test(NAME prismlab_editor_screenshot
             COMMAND PrismLabEditor --screenshot ${CMAKE_BINARY_DIR}/smoke_screenshot.png --after 6 --scene material --size 960x600)
    # Device loss: the native Vulkan device is declared lost at frame 3 of a hidden window; the run must recreate the device, the swapchain and
    # the GPU resources, keep the document and finish the smoke frames, and say so (exit 77 = no native Vulkan here).
    add_test(NAME prismlab_editor_smoke_device_lost
             COMMAND PrismLabEditor --smoke --renderer vulkan-native --inject-device-loss 3)
    set_tests_properties(prismlab_editor_smoke_device_lost PROPERTIES
        PASS_REGULAR_EXPRESSION "device loss: recovered 1 time" SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK gpu)
    # The same on an SDL renderer: it reports its textures as lost, and the run makes all of them again.
    add_test(NAME prismlab_editor_smoke_sdl_renderer_reset
             COMMAND PrismLabEditor --smoke --renderer software --inject-device-loss 2)
    set_tests_properties(prismlab_editor_smoke_sdl_renderer_reset PROPERTIES
        PASS_REGULAR_EXPRESSION "device loss: recovered 1 time" TIMEOUT 120 RESOURCE_LOCK gpu)
    # A device that cannot be made again ends the run with exit 1, never with "smoke ok".
    add_test(NAME prismlab_editor_smoke_device_unrecovered_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1
                     "-DEXPECTED_OUTPUT=the Vulkan device was lost after"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--renderer;vulkan-native;--inject-device-loss;2"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # ExpectExitCode.cmake turns the skip code of a machine without native Vulkan (77) into this line.
    set_tests_properties(prismlab_editor_smoke_device_unrecovered_exits_1 PROPERTIES
        ENVIRONMENT "PRISMLAB_FAIL_DEVICE_RECOVERY=1" SKIP_REGULAR_EXPRESSION "expected exit code 1, got 77"
        TIMEOUT 120 RESOURCE_LOCK gpu)
    # Such a run ends without a question, and the driver may take the process down while the device is made again, so the
    # unsaved work has to be in an autosave file by then.
    add_test(NAME prismlab_editor_smoke_device_unrecovered_keeps_the_work
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEDITOR=$<TARGET_FILE:PrismLabEditor> -DFOLDER=${CMAKE_BINARY_DIR}/DeviceLostAutosave
                     -DRECOVERY=1 -DEXPECTED_EXIT=1 -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectAutosaveAfterDeviceLoss.cmake)
    add_test(NAME prismlab_editor_smoke_device_lost_crash_keeps_the_work
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEDITOR=$<TARGET_FILE:PrismLabEditor> -DFOLDER=${CMAKE_BINARY_DIR}/DeviceCrashAutosave
                     -DRECOVERY=crash -DEXPECTED_EXIT=3 -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectAutosaveAfterDeviceLoss.cmake)
    set_tests_properties(prismlab_editor_smoke_device_unrecovered_keeps_the_work
                         prismlab_editor_smoke_device_lost_crash_keeps_the_work PROPERTIES
        SKIP_REGULAR_EXPRESSION "skipped: no native Vulkan" TIMEOUT 120 RESOURCE_LOCK gpu)
    # The editor tests may create a GPU device (preview, stress scene): one at a time, like the render tests (RESOURCE_LOCK gpu).
    set_tests_properties(prismlab_editor_smoke prismlab_editor_screenshot PROPERTIES RESOURCE_LOCK gpu)
    if(ENGINE_EDITOR_SELFTEST)
        set_tests_properties(prismlab_editor_selftest PROPERTIES RESOURCE_LOCK gpu)
    endif()
    foreach(scene material stress showcase empty)
        set_tests_properties(prismlab_editor_smoke_${scene} PROPERTIES RESOURCE_LOCK gpu)
    endforeach()
    # --cull forces the culling path of the editor's renderers (the stress picture and the material preview): the run fails
    # when a renderer took the other path; exit code 77 = skipped (no GPU device, or no GPU culler for gpu). A headless
    # screenshot run, because the stress picture's renderer is made after the three frames of --smoke.
    foreach(cull cpu gpu)
        add_test(NAME prismlab_editor_smoke_cull_${cull}
                 COMMAND PrismLabEditor --screenshot ${CMAKE_BINARY_DIR}/smoke_cull_${cull}.png --after 10 --scene stress
                         --open stress-3d --cull ${cull})
        set_tests_properties(prismlab_editor_smoke_cull_${cull} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK gpu)
    endforeach()
    # --cull must still hold on the device made after a loss. A screenshot run for the same reason as above.
    foreach(cull cpu gpu)
        add_test(NAME prismlab_editor_screenshot_device_lost_cull_${cull}
                 COMMAND PrismLabEditor --screenshot ${CMAKE_BINARY_DIR}/device_lost_cull_${cull}.png --after 10 --scene stress
                         --open stress-3d --renderer vulkan-native --inject-device-loss 3 --cull ${cull})
        set_tests_properties(prismlab_editor_screenshot_device_lost_cull_${cull} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120
                             RESOURCE_LOCK gpu)
    endforeach()
    # The `cmake -P` tests below name CMAKE_TEST_LAUNCHER, which CMake adds by itself only to tests of a target.
    # A screenshot that cannot be written must fail the run.
    add_test(NAME prismlab_editor_screenshot_unwritable_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=screenshot FAILED"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--screenshot;${CMAKE_BINARY_DIR}/no_such_folder/shot.png;--after;2"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    set_tests_properties(prismlab_editor_screenshot_unwritable_exits_1 PROPERTIES RESOURCE_LOCK gpu)
    # So must a zone table that cannot be written.
    add_test(NAME prismlab_editor_zone_summary_unwritable_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=zone summary not written"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--zone-summary;${CMAKE_BINARY_DIR}/no_such_folder/zones.txt"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    set_tests_properties(prismlab_editor_zone_summary_unwritable_exits_1 PROPERTIES RESOURCE_LOCK gpu)
    # A run that is told to end before its picture was taken (Ctrl+C, a job that is cancelled) is no success.
    find_program(PRISMLAB_TIMEOUT_PROGRAM timeout)
    if(UNIX AND PRISMLAB_TIMEOUT_PROGRAM)
        add_test(NAME prismlab_editor_interrupted_screenshot_exits_1
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=ended before"
                         "-DCOMMAND_LINE=${PRISMLAB_TIMEOUT_PROGRAM};--preserve-status;-s;TERM;20;$<TARGET_FILE:PrismLabEditor>;--screenshot;${CMAKE_BINARY_DIR}/interrupted.png;--after;100000000"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
        set_tests_properties(prismlab_editor_interrupted_screenshot_exits_1 PROPERTIES TIMEOUT 120 RESOURCE_LOCK gpu)
    endif()
    # A tour or a panel that was asked for and is not there must fail a scripted run.
    add_test(NAME prismlab_editor_missing_tour_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=Tour:"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--tour;no_such.tour.json"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_missing_tour_after_1_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=Tour:"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--screenshot;${CMAKE_BINARY_DIR}/smoke_screenshot_tour.png;--after;1;--tour;no_such.tour.json"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_unknown_panel_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=Unknown panel"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--open;no-such-panel"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # A short screenshot run still does what was asked for: the import and the panel come in the second and third frame.
    add_test(NAME prismlab_editor_missing_import_after_1_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=no_such"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--screenshot;${CMAKE_BINARY_DIR}/smoke_screenshot_early.png;--after;1;--import;no_such.mtlx"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_unknown_panel_after_1_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=Unknown panel"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--screenshot;${CMAKE_BINARY_DIR}/smoke_screenshot_early.png;--after;1;--open;no-such-panel"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    set_tests_properties(prismlab_editor_missing_import_after_1_exits_1 prismlab_editor_unknown_panel_after_1_exits_1 PROPERTIES RESOURCE_LOCK gpu)
    # A flag typed with one dash must not be dropped: the run would go on without it.
    add_test(NAME prismlab_editor_one_dash_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=unknown flag -size"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;-size;800x600"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # A mistyped thread count must not start a thread for every unit of it.
    add_test(NAME prismlab_editor_too_many_jobs_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=is outside"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--jobs;1025"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # A file flag without a value (an empty variable of a script) must not open the editor.
    add_test(NAME prismlab_editor_empty_screenshot_path_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=needs a value"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--screenshot="
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # --document opens a saved document on the first frame and fails a scripted run that cannot; --save-document writes the
    # open one from a headless run, so a saved scene opens again.
    add_test(NAME prismlab_editor_missing_document_exits_1
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1 "-DEXPECTED_OUTPUT=no_such"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--document;no_such.prismdoc"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_document_with_import_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=cannot be combined"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--document;a.prismdoc;--import;a.mtlx"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_document_with_tour_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=cannot be combined"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--document;a.prismdoc;--tour;a.tour.json"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_save_document_needs_a_headless_run_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=requires --smoke or --screenshot"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--save-document;a.prismdoc"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # A file of an earlier run must not let the open test pass: the fixtures delete the old file (and its undo and backup files),
    # then the save test writes it, then the open test reads it. Naming the open test alone runs all three.
    add_test(NAME prismlab_editor_clean_saved_document
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -E rm -f ${CMAKE_BINARY_DIR}/smoke_saved.prismdoc ${CMAKE_BINARY_DIR}/smoke_saved.prismdoc.undo
                     ${CMAKE_BINARY_DIR}/smoke_saved.prismdoc.bak)
    add_test(NAME prismlab_editor_save_document
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=0 "-DEXPECTED_OUTPUT="
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--scene;pbr;--save-document;${CMAKE_BINARY_DIR}/smoke_saved.prismdoc"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_open_saved_document
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=0 "-DEXPECTED_OUTPUT="
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--document;${CMAKE_BINARY_DIR}/smoke_saved.prismdoc"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    set_tests_properties(prismlab_editor_missing_document_exits_1 prismlab_editor_save_document prismlab_editor_open_saved_document
        PROPERTIES RESOURCE_LOCK gpu)
    set_tests_properties(prismlab_editor_clean_saved_document PROPERTIES FIXTURES_SETUP SavedDocumentCleaned)
    set_tests_properties(prismlab_editor_save_document PROPERTIES FIXTURES_REQUIRED SavedDocumentCleaned
        FIXTURES_SETUP SavedDocumentWritten)
    set_tests_properties(prismlab_editor_open_saved_document PROPERTIES FIXTURES_REQUIRED SavedDocumentWritten)
    # These three would open a window on the desktop if their refusal ever broke: the dummy video driver has none.
    set_tests_properties(prismlab_editor_document_with_import_exits_2 prismlab_editor_document_with_tour_exits_2
        prismlab_editor_save_document_needs_a_headless_run_exits_2 PROPERTIES ENVIRONMENT "SDL_VIDEO_DRIVER=dummy" TIMEOUT 60)
    set_tests_properties(prismlab_editor_missing_tour_exits_1 prismlab_editor_missing_tour_after_1_exits_1
        prismlab_editor_unknown_panel_exits_1 PROPERTIES RESOURCE_LOCK gpu)
    add_test(NAME prismlab_editor_unknown_scene_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=unknown scene"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--scene;no-such-scene"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    add_test(NAME prismlab_editor_bad_size_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=--size expects"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--size;800"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # --size values the parser must refuse before a window exists: past the largest window (16384), a number that does not fit an
    # int (4294968576 is 2^32 + 1280, which a wrapping read takes for 1280), zero, a negative number, trailing text and a missing
    # width. The "=" form carries the negative number: a separate "-5x3" would read as a flag.
    foreach(badSize 16385x720 720x16385 4294968576x720 0x0 -5x3 1280x720y x720)
        add_test(NAME prismlab_editor_bad_size_${badSize}_exits_2
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=--size expects WIDTHxHEIGHT of 1 to 16384"
                         "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--size=${badSize}"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    endforeach()
    add_test(NAME prismlab_editor_bad_cull_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=--cull expects"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--cull;fast"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    # --ui-scale out of its range (0.5 to 4) is a usage error; the value is not clamped.
    add_test(NAME prismlab_editor_bad_ui_scale_exits_2
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=--ui-scale expects"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--ui-scale;9"
                     -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    if(ENGINE_EDITOR_SELFTEST)
        add_test(NAME prismlab_editor_selftest_other_scene_exits_2
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=material scene only"
                         "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--selftest;--scene;empty"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    else()
        # A release build refuses --selftest (and any --demo) instead of running it.
        add_test(NAME prismlab_editor_selftest_disabled_exits_2
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=ENGINE_EDITOR_SELFTEST"
                         "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--selftest;--scene;material"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
    endif()
    if(ENGINE_EDITOR_SELFTEST)
        add_test(NAME prismlab_editor_demo_other_scene_exits_2
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=material scene only"
                         "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--demo;link;--scene;empty"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
        add_test(NAME prismlab_editor_unknown_demo_exits_2
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=unknown demo"
                         "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabEditor>;--smoke;--demo;no-such-demo"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
        # Every scripted demo (the mouse input of the demos) runs headless on the material scene to its end.
        foreach(demo link box hover menu)
            add_test(NAME prismlab_editor_demo_${demo} COMMAND PrismLabEditor --smoke --demo ${demo} --scene material)
            set_tests_properties(prismlab_editor_demo_${demo} PROPERTIES TIMEOUT 120 RESOURCE_LOCK gpu)
        endforeach()
    endif()
endif()

# Headless tests of the document file, of field-level undo (they need the generated node catalogue) and of the Outliner tree.
if(PRISMLAB_BUILD_TESTS AND NOT ANDROID)
    engine_add_tests(PrismLabEditorDocumentTests TEST prismlab_editor_document_tests SOURCES Tests/DocumentTests.cpp Tests/DocumentSaveTests.cpp Tests/HistoryTourTests.cpp Tests/OutlinerPanelTests.cpp Tests/TouchpadWheelTests.cpp Tests/ModelLoadTests.cpp
        Tests/PreviewHashTests.cpp Tests/FileHandlingTests.cpp Tests/ModelViewerPanelTests.cpp Tests/NodeClipboardTests.cpp Tests/PrivateClipboardTests.cpp Tests/FrameGraphPanelTests.cpp Tests/UIScaleTests.cpp Tests/PreRotationTests.cpp Tests/FrameCapturePixelsTests.cpp Tests/PanelCoverageTests.cpp Tests/MemorySoakTests.cpp
        Tests/LifecycleActionsTests.cpp Tests/SettingsLockTests.cpp Tests/RetiredDescriptorAgeTests.cpp Tests/VulkanDeviceLossTests.cpp Tests/TourPointerTests.cpp Tests/WidgetCoverageTests.cpp Tests/ViewerLightingTests.cpp
        LIBS prismlab::editor)
    set_tests_properties(prismlab_editor_document_tests PROPERTIES SKIP_RETURN_CODE 77)  # engine::test::EXIT_SKIPPED: a save-block check that cannot run (root)
    # Random sessions of the material document, the editor and the Outliner; environment variables ask for more seeds (Docs/TESTING.md).
    engine_add_tests(PrismLabEditorRandomTests TEST prismlab_editor_random_tests
        SOURCES Tests/DocumentRandomEditTests.cpp Tests/EditorRandomUseTests.cpp Tests/OutlinerRandomTests.cpp LIBS prismlab::editor)
    target_compile_definitions(PrismLabEditorRandomTests PRIVATE PRISMLAB_EXAMPLES_FOLDER="${CMAKE_SOURCE_DIR}/Examples/")
    # Its own executable because it replaces the global operator new: what a drag frame's recompile and node read take from the heap.
    if(NOT "thread" IN_LIST PRISMLAB_SANITIZE)  # ThreadSanitizer's runtime defines operator new itself
        engine_add_tests(PrismLabEditorAllocationTests TEST prismlab_editor_allocation_tests SOURCES Tests/EditorAllocationTests.cpp LIBS prismlab::editor)
        # Same reason: counts the operator new calls of the per-frame profile plotting (reflect::PlotStats).
        engine_add_tests(PrismLabEditorProfileStatsTests TEST prismlab_editor_profile_stats_tests SOURCES Tests/ProfileStatsAllocationTests.cpp LIBS prismlab::editor)
    endif()
    # Not a CTest test: the cost of rebuilding the Frame Graph panel's rows when the plan changes.
    engine_add_benchmark(PrismLabFrameGraphPanelBench SOURCES Bench/FrameGraphPanelBench.cpp LIBS prismlab::editor)
    # The tour tests read the bundled tours from the source tree (a build-time path, not a committed one).
    target_compile_definitions(PrismLabEditorDocumentTests PRIVATE PRISMLAB_TOUR_FOLDER="${CMAKE_CURRENT_SOURCE_DIR}/Tours/")
    # The widget coverage test reads the names of the editor's controls.
    target_compile_definitions(PrismLabEditorDocumentTests PRIVATE PRISMLAB_WIDGET_NAMES_FILE="${CMAKE_CURRENT_SOURCE_DIR}/Tests/WidgetNames.txt")
    # The debugger view (Editor.natvis): well-formed, in the schema subset the project's views use.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME prismlab_editor_natvis COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Tools/CheckSource.py" --rule view-files "${CMAKE_CURRENT_SOURCE_DIR}/Editor.natvis")
    target_compile_definitions(PrismLabEditorDocumentTests PRIVATE PRISMLAB_EXAMPLES_FOLDER="${CMAKE_SOURCE_DIR}/Examples/")
    # The three GPU panels on one EditorGPU: one device is created, and each panel draws the same picture as with a device of
    # its own. Off screen (a software SDL_Renderer on a surface); exit code 77 = skipped (no GPU, no shaders or no DXC).
    add_executable(PrismLabEditorGPUTests Tests/SharedGPUTest.cpp EditorGPU.cpp StressGPU.cpp ModelViewerGPU.cpp)
    target_link_libraries(PrismLabEditorGPUTests
        PRIVATE engine::doctest prismlab::editor prismlab::render_gpu prismlab_vulkan_thirdparty engine::jobs engine::platform ${PRISMLAB_SDL_TARGET})
    engine_target_warnings(PrismLabEditorGPUTests)
    engine_embed_manifest(PrismLabEditorGPUTests)
    if(TARGET prismlab_render_shaders)  # without Python no shader target exists and configure must not fail
        add_dependencies(PrismLabEditorGPUTests prismlab_render_shaders)
    endif()
    # The PNG writers of --screenshot, --tour-frames and --selftest-frames (no window, no GPU).
    engine_add_tests(PrismLabEditorFrameSequenceTests TEST prismlab_editor_frame_sequence_tests SOURCES Tests/FrameSequenceTests.cpp FrameSequence.cpp Screenshot.cpp
        LIBS engine::core engine::jobs engine::platform ${PRISMLAB_SDL_TARGET})
    target_include_directories(PrismLabEditorFrameSequenceTests PRIVATE ..)
    # The native Vulkan UI host on a turned display, with pretended Vulkan entry points (no GPU, no window on screen); exit code 77 =
    # skipped (no compiled shaders).
    add_executable(PrismLabEditorVulkanHostTests Tests/VulkanUIHostTests.cpp Screenshot.cpp VulkanUIHost.cpp VulkanPreRotation.cpp VulkanImGuiPipeline.cpp VulkanCanvas.cpp)
    target_link_libraries(PrismLabEditorVulkanHostTests
        PRIVATE engine::doctest prismlab::editor prismlab::render_gpu prismlab_vulkan_thirdparty engine::platform imgui ${PRISMLAB_SDL_TARGET})
    engine_target_warnings(PrismLabEditorVulkanHostTests)
    engine_embed_manifest(PrismLabEditorVulkanHostTests)
    if(TARGET prismlab_render_shaders)
        add_dependencies(PrismLabEditorVulkanHostTests prismlab_render_shaders)
    endif()
    add_test(NAME prismlab_editor_vulkan_host_tests COMMAND PrismLabEditorVulkanHostTests)
    set_tests_properties(prismlab_editor_vulkan_host_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    # The saves made for SDL's lifecycle events (no window, no GPU).
    engine_add_tests(PrismLabEditorLifecycleTests TEST prismlab_editor_lifecycle_tests SOURCES Tests/LifecycleWatchTests.cpp LifecycleWatch.cpp
        LIBS engine::core ${PRISMLAB_SDL_TARGET})
    target_include_directories(PrismLabEditorLifecycleTests PRIVATE ..)
    if(WIN32)
        # The program LifecycleWatchTests.cpp starts with a console of its own, to have it send what a terminal sends.
        add_executable(PrismLabEditorLifecycleChild Tests/LifecycleChild.cpp LifecycleWatch.cpp)
        target_include_directories(PrismLabEditorLifecycleChild PRIVATE ..)
        target_link_libraries(PrismLabEditorLifecycleChild
            PRIVATE engine::core engine::quiet_crash_dialogs ${PRISMLAB_SDL_TARGET})
        engine_target_warnings(PrismLabEditorLifecycleChild)
        engine_embed_manifest(PrismLabEditorLifecycleChild)
        add_dependencies(PrismLabEditorLifecycleTests PrismLabEditorLifecycleChild)
        target_compile_definitions(PrismLabEditorLifecycleTests
            PRIVATE PRISMLAB_LIFECYCLE_CHILD_PATH="$<TARGET_FILE:PrismLabEditorLifecycleChild>")
    endif()
    # What fingers do to the widgets under them (no window, no GPU).
    engine_add_tests(PrismLabEditorInputTests TEST prismlab_editor_input_tests SOURCES Tests/EditorInputTests.cpp EditorInput.cpp
        LIBS prismlab::editor imgui ${PRISMLAB_SDL_TARGET})
    target_include_directories(PrismLabEditorInputTests PRIVATE ..)
    # A short tour recorded with the native Vulkan renderer in a hidden window: numbered PNG files of the window size that are not
    # one colour. Exit code 77 = skipped (no Vulkan 1.3 device or no video device).
    if(Python3_Interpreter_FOUND AND NOT PRISMLAB_OHOS_APP)
        add_test(NAME prismlab_editor_frame_capture_vulkan
                 COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I ${CMAKE_CURRENT_SOURCE_DIR}/Tests/EditorChecks.py --rule frame-sequence
                         $<TARGET_FILE:PrismLabEditor> ${CMAKE_CURRENT_SOURCE_DIR}/Tests/Data/FrameCapture.tour.json
                         ${CMAKE_BINARY_DIR}/FrameCaptureVulkan 640 360)
        set_tests_properties(prismlab_editor_frame_capture_vulkan PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK gpu)
    endif()
    # A step of a tour can end the tour: the recording of it ends too, as a failed one.
    if(Python3_Interpreter_FOUND AND NOT PRISMLAB_OHOS_APP)
        add_test(NAME prismlab_editor_stopped_tour
                 COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I ${CMAKE_CURRENT_SOURCE_DIR}/Tests/EditorChecks.py --rule stopped-tour
                         $<TARGET_FILE:PrismLabEditor> ${CMAKE_CURRENT_SOURCE_DIR}/Tests/Data/StoppedTour.tour.json
                         ${CMAKE_BINARY_DIR}/StoppedTour)
        set_tests_properties(prismlab_editor_stopped_tour PROPERTIES TIMEOUT 300 RESOURCE_LOCK gpu)
    endif()
    # Started by a double-click the editor has a console to itself, and closing that window ends the process without a question.
    if(WIN32 AND Python3_Interpreter_FOUND)
        add_test(NAME prismlab_editor_console_window
                 COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I ${CMAKE_CURRENT_SOURCE_DIR}/Tests/EditorChecks.py --rule console-window
                         $<TARGET_FILE:PrismLabEditor> ${CMAKE_CURRENT_SOURCE_DIR}/Tours/CompleteFeatureShowcase.tour.json
                         ${CMAKE_BINARY_DIR}/ConsoleWindow)
        set_tests_properties(prismlab_editor_console_window PROPERTIES TIMEOUT 90 RESOURCE_LOCK gpu)
    endif()
    add_test(NAME prismlab_editor_gpu_tests COMMAND PrismLabEditorGPUTests)
    set_tests_properties(prismlab_editor_gpu_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 RESOURCE_LOCK gpu)
endif()
