# Platform status

One row per platform and compiler: the highest level reached, when, the command, and where the evidence is.
Levels: level 0 compiles, level 1 unit tests pass, level 2 headless app run (dummy video driver), level 3 GPU run with image readback compared to golden, level 4 runs in an emulator with a log or screenshot, level 5 interactive check by the user.
A row states only what was run; "not run" is written where it applies.

| Platform | Rung | Date | Command | Evidence |
|---|---|---|---|---|
| Windows, MinGW GCC (`window`, default tree) | level 2 | 2026-11-01 | `python -I tools/check.py` and `python -I tools/scenes.py --compilers window` | unit tests and `--smoke` PASS; all 4 scenes rendered headless: `build/screenshots/window-<scene>.png`; level 3 (GPU golden) belongs to the renderer rows in `source/render` |
| Windows, MSVC | level 2 | 2026-11-01 | `python -I tools/check.py --compilers msvc` and `python -I tools/scenes.py --compilers msvc` | tests, smoke, `asInvoker` manifest check PASS; `build/screenshots/msvc-<scene>.png` |
| Windows, clang-cl, clang++ | level 2 | 2026-11-01 | `python -I tools/check.py --compilers clang-cl,clang` | tests, smoke, manifest PASS (last full matrix run, 2026-11-02, `check.py --compilers all`); scenes not run |
| Windows, zig c++ | level 1 | 2026-11-01 | `python -I tools/check.py --compilers zig` | libraries, tests and the SDL/ImGui editor build; `--smoke` and a showcase screenshot ran (2026-11-01, `build/zig-app`); `python -I tools/check.py --compilers zig` PASS (configure, build, test, smoke) |
| Linux (WSL Ubuntu), GCC 13 | level 2 | 2026-11-01 | `python -I tools/check.py --compilers linux-gcc` and `python -I tools/scenes.py --compilers linux-gcc` | tests and `--smoke` PASS; `--scene material|stress|showcase|empty --screenshot` all PASS (1920x1080 PNGs): `build/screenshots/linux-gcc-<scene>.png` |
| Linux (WSL Ubuntu), clang | level 2 | 2026-11-01 | `python -I tools/check.py --compilers linux-clang` and `python -I tools/scenes.py --compilers linux-clang` | same as GCC: `build/screenshots/linux-clang-<scene>.png` |
| Android x86_64, API 36 emulator (`PrismLab_API_36_ATD_x86_64`), baseline minSdk 29 | level 4 | 2026-11-01 | `python -I tools/android.py run --abi x86_64 --args "--scene showcase" --touch` | headless emulator: APK installed and launched, process alive, `libSDL3.so` loaded, `engine: rendered 3 frames: video driver android, renderer opengles2`; screen capture of the real display `build/android-logs/screen-x86_64-showcase.png` (1280x720, `adb exec-out screencap`); touch: `build/android-logs/screen-x86_64-showcase-touch.png` and the log lines below; logcat `build/android-logs/logcat-x86_64.txt` |
| Android arm64-v8a | level 0 | 2026-11-01 | `python -I tools/android.py build --abi arm64-v8a` | APK builds (8.1 MiB); never run (the only emulator image is x86_64) |
| OpenHarmony | not started | - | - | last |

## Android touch mapping

Source: `source/editor/touch.cpp` (pure maths, tests in `tests/touch_tests.cpp`) and the glue in `source/editor/main.cpp`.
One finger keeps SDL's touch-to-mouse mapping (left button: select, move nodes, box select).
Two fingers: SDL's own `SDL_EVENT_PINCH_UPDATE` (Android's scale gesture detector) becomes mouse-wheel notches at the finger centre (pinch zoom, 10 percent per notch like the wheel), the finger centre drives a held middle button (canvas pan; SDL has no two-finger pan event).
SDL's synthesized mouse events are dropped while a two-finger gesture runs.

Proof on the emulator: `platform/android/EditorActivity.java` injects a two-finger pinch out and a two-finger drag into the window as Android `MotionEvent`s (`--touch`), so the events travel Android view system -> SDL -> `SDL_EVENT_FINGER_*` -> gesture code -> ImGui -> canvas. The app logs each canvas view change; the run showed zoom 0.620 -> 2.325 (clamped at 2.5; screenshot shows 248%) and then pan 627.6,411.2 -> 564.0,418.3.
Not covered: the kernel input path (`sendevent` into the emulator's virtio touch devices did not reach the app on this headless emulator: Android reports those devices as inoperable until their display exists), and any real touch screen (level 5).

## Notes

- The emulator display is set to 1280x720 during `run` (`wm size`); the AVD default is a 320x640 phone and the editor layout has no phone mode yet.
- The Android renderer path is SDL_Renderer (OpenGL ES 2 on the emulator); the SDL GPU/Vulkan renderer (source/render) is not exercised on Android yet.
- Android builds have reflection (`engine/reflect`) off: metagen cannot run on the target; the hand-written inspector is used (log line `Inspector: reflection not built in`).
