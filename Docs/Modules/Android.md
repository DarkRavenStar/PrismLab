# Android

PrismLab on Android is the same editor source ([`Source/Editor`](../../Source/Editor)) built as `libmain.so` and started by SDL3's Java host.
The Java/Gradle project is generated, disposable and ignored: `Build/AndroidHost/<abi>/org.prismlab.editor/`.
Everything is driven by [Tools/Android.py](../../Tools/Android.py).
Nothing machine specific is stored in the repository.

## Baseline

The baseline is Android 10 (minSdk 29).
compileSdk and targetSdk are 36.
A window starts on native Vulkan, which needs a Vulkan 1.3 device ([RendererChoice.h](../../Source/Editor/RendererChoice.h)).
When native Vulkan cannot start, the editor draws with SDL's GPU renderer (`gpu`).
When that cannot start either, it draws with SDL's default renderer.
On the emulator's SwiftShader device (Vulkan 1.2) the `gpu` renderer does start.
`Tools/Android.py render` also packages the renderer tool `PrismLabRender` as a render-only APK.

## Commands

```
python -I Tools/Android.py doctor                 # what was found: SDK, NDK, JDK, AVD, Gradle home
python -I Tools/Android.py host --abi x86_64      # generate the Gradle host only
python -I Tools/Android.py build --abi x86_64     # host + debug APK; needs DXC, or --shaders DIR
python -I Tools/Android.py run                    # build, start the AVD headless, install, launch, read logcat, stop the emulator
python -I Tools/Android.py run --touch            # the same run, plus a two-finger pinch and drag injected into the canvas
python -I Tools/Android.py show                   # like run, but with a window and left running; reuses a built APK (--rebuild)
python -I Tools/Android.py stop                   # end the first emulator adb lists (the one show left open)
python -I Tools/Android.py render                 # PrismLabRender as a render-only APK: device caps and golden checks on the emulator
```

Emulator runs are timing-sensitive: run them alone on the machine.
For a native build without Gradle, configure with `python -I Tools/Toolchains.py run android-arm64 -- cmake --preset android-arm64`.
The script finds the NDK, builds `Metagen` for this machine and passes both to the preset.
Build with `python -I Tools/Toolchains.py run android-arm64 -- cmake --build --preset android-arm64`.
For the emulator ABI, use `android-x86_64` in both places.

## What `host` does

1. Runs SDL's `build-scripts/create-android-project.py` from the pinned SDL submodule ([`ThirdParty/sdl`](../../ThirdParty/sdl)) for package `org.prismlab.editor`.
2. Patches the generated `app/build.gradle`.
   It sets the SDK levels, the discovered NDK version, the ABI and `-DANDROID_STL=c++_shared`.
   It also points the CMake root at this repository's [`CMakeLists.txt`](../../CMakeLists.txt).
   The NDK, minimum SDK and CMake argument replacements are checked, so a changed SDL template fails the build; the compile and target SDK substitutions are not checked.
3. Lets SDL's `openFileDescriptor` return -1 for a `content://` file Android refuses to open, as it does for a missing one.
   Without this the refusal stays pending as a Java exception and ends the app later.
4. Writes `local.properties` with the discovered SDK (the global configuration stays untouched).

On Android the root CMake builds SDL as a shared library, because the Java classes load `libSDL3.so`.
It builds the editor as `libmain.so` and skips the CLI and the tests.

## Discovery

Environment variable first, then the usual install folders:

- `ANDROID_HOME` or `ANDROID_SDK_ROOT`
- `ANDROID_NDK_HOME`
- `JAVA_HOME`:
  JDK 17 or 21.
  Eclipse Adoptium is scanned.
- `ANDROID_AVD_HOME`, else `~/.android/avd`, where Android Studio puts its images
- `GRADLE_USER_HOME`: once this cache holds the Android plugin, Gradle runs `--offline`.

The scripts download nothing themselves.
On a new machine Gradle fetches its plugins once.
If something is still missing later, the build fails and names the option `--online`.

## Test status

Commands, results and limits of the runs on an emulator and on a phone are in [PLATFORM_STATUS.md](../PLATFORM_STATUS.md).

- `python -I Tools/Android.py build` builds the x86_64 APK.
- The editor starts on the Android 16 (API 36) x86_64 emulator and renders 3 frames.
  `Build/AndroidLogs/logcat-x86_64.txt` then has the SDL lines, `libSDL3.so` loaded, and `rendered 3 frames: video driver android, renderer gpu`, and the process is still alive.
- The render-only APK of `PrismLabRender` runs on the x86_64 emulator with Vulkan, and `python -I Tools/Android.py render` compares its images with the goldens.
- The arm64-v8a editor and the golden images ran translated on the API 36 x86_64 emulator.
- On a Pixel 6 Pro (Android 16, arm64-v8a) the editor ran on native Vulkan, as a debug APK started from `adb`, with simulated touch input only.
  Frame times are in [PERFORMANCE.md](../PERFORMANCE.md#frame-time).

[`Tools/Android.py`](../../Tools/Android.py) starts the virtual device (AVD) given with `--avd NAME`, or else one whose image runs the chosen ABI.
The emulator results above are from API 36 x86_64 images, although the baseline is API 29.
The API 29 x86_64 image runs the editor on the host GPU (`--gpu host`: three frames on native Vulkan).
With the software GPU (`swiftshader_indirect`) it freezes the emulator on the first Vulkan frame, so `Tools/Android.py run` and `render` use the host GPU on an API 29 image unless `--gpu` is given.
The API 36 image works with both.

## 16 KB pages

Android 15 devices can run with 16 KB memory pages.
An app that targets Android 15 or later fails to load a library whose segments or whose place in the APK are aligned to 4 KB only.
[Tools/CheckBinaries.py](../../Tools/CheckBinaries.py) `--rule alignment` checks this without a device:

```
python -I Tools/CheckBinaries.py --rule alignment path/to/app-debug.apk      # arm64-v8a and x86_64 libraries of an APK
python -I Tools/CheckBinaries.py --rule alignment Build/AndroidARM64        # every .so below a folder
python -I Tools/CheckBinaries.py --rule alignment --selftest
```

It reads every PT_LOAD alignment of each 64-bit library (at least 16384 is required) and, for a library stored uncompressed in an APK, its offset in the file (a multiple of 16384).
`Tools/Android.py build` runs it on the APK and prints a warning for each problem.
The NDK from r28 on links with 16 KB segments by default, and Android Gradle plugin 8.5.1 or newer aligns stored libraries in the APK; the pinned template uses 8.7.3.
Exit code 0 means all aligned, 1 at least one problem, 2 bad arguments or nothing to check.

The editor also ran on an API 36 emulator image with 16 KB pages (three frames on native Vulkan, touch included).
That image freezes the emulator with the software GPU, so pass `--gpu host`:

```
python -I Tools/Android.py run --abi x86_64 --avd NAME --gpu host --touch
```

## Notes

- `run` sets the emulator display to 1280x720 with `wm size`.
  The AVD default is a 320x640 phone, which is small for the editor's panels.
- A plain native executable cannot use SDL on Android, because SDL needs the Java VM.
  The renderer tool therefore needs an app process.
- Android system-bar insets:
  `ReserveSystemBars` in [`Source/Editor/EditorHostEvents.cpp`](../../Source/Editor/EditorHostEvents.cpp) queries `SDL_GetWindowSafeArea` each frame on Android (ignoring empty safe areas) and hands the insets to `ReserveWindowEdges` ([`Source/Editor/EditorInput.cpp`](../../Source/Editor/EditorInput.cpp)).
  That adds them to the work area of the main ImGui viewport, so the menu bar and the status bar start at the insets and the dock space gets what the two bars leave (test `TheDockSpaceStaysClearOfTheBarsWhenTheSystemTakesEdges`).
  On a Pixel 6 Pro (Android 16, native Vulkan, landscape) the menu bar starts below the status bar, the camera-cutout side and the navigation bar stay outside the dock space, and nothing of the editor is drawn under them.
  The editor is landscape only (`SDL_HINT_ORIENTATIONS` is `LandscapeLeft LandscapeRight`).
  Narrow docks stack their content (Model Viewer picture above its controls, Outliner buttons on new rows).
- Android `content://` URIs:
  [`Source/Platform/ContentURI.h`](../../Source/Platform/ContentURI.h) plugs an Android `SDL_IOFromFile` handler (registered in [`Source/Editor/EditorHost.cpp`](../../Source/Editor/EditorHost.cpp)) into `platform::ReadWholeFile` and `platform::WriteFileAtomically`, and the editor makes no sibling `.bak` file and no absolute path for a `content://` URI ([`Source/Editor/DocumentSave.cpp`](../../Source/Editor/DocumentSave.cpp), `FileHandling.cpp`).
  [`Platform/Android/EditorActivity.java`](../../Platform/Android/EditorActivity.java) keeps the access to a picked document (`takePersistableUriPermission`), so that Open Recent and a recovered autosave still reach it after the app was closed.
  Covered by desktop unit tests (`FileReadTests.cpp`, `FileWriteTests.cpp`); not yet exercised interactively on a device.

## Android touch mapping

Source: [`Source/Editor/TouchGestures.cpp`](../../Source/Editor/TouchGestures.cpp) (pure maths, tests in [`Tests/TouchGestureTests.cpp`](../../Tests/TouchGestureTests.cpp)) and the glue (`HandleTouch`) in [`Source/Editor/EditorInput.cpp`](../../Source/Editor/EditorInput.cpp).
One finger keeps SDL's touch-to-mouse mapping.
The left button selects, moves nodes and box selects.
A swipe up or down in a panel, menu or popup with more rows than room scrolls it ([`Source/UI/FingerScroll.cpp`](../../Source/UI/FingerScroll.cpp)); the item under the finger does not run, while a tap runs it.
Two fingers do two things:

- SDL's own `SDL_EVENT_PINCH_UPDATE` comes from Android's scale gesture detector.
  It becomes mouse-wheel notches at the finger centre.
  This is pinch zoom, at 10 percent per notch like the wheel.
- The finger centre drives a held middle button, which pans the canvas.
  SDL has no two-finger pan event.

A one-finger long press (500 ms, less than 12 pixels of movement at UI scale 1, more at a larger scale) cancels the drag and sends a right click.
SDL's synthesized mouse events are dropped while a two-finger gesture or a long press runs.

Command line:
the intent extra `args` is split into the arguments of `main()` by [`Platform/Android/CommandLine.java`](../../Platform/Android/CommandLine.java): white space separates them, and quotes keep an argument with spaces whole.

Emulator test:
[`Platform/Android/EditorActivity.java`](../../Platform/Android/EditorActivity.java) injects a two-finger pinch out and a two-finger drag into the window as Android `MotionEvent`s (`--touch`).
The events travel Android view system -> SDL -> `SDL_EVENT_FINGER_*` -> gesture code -> ImGui -> canvas.
The app logs each canvas view change.
The log shows `pinch out zoom <start> -> <end> (OK)` (the canvas zoom is limited to 2.5), then a `two-finger drag: pan ... (OK)` line.
The committed picture [AndroidShowcaseTouch.png](../Screenshots/AndroidShowcaseTouch.png) was taken after both gestures.
Not covered:

- The kernel input path. `sendevent` into the emulator's virtio touch devices did not reach the app on the headless emulator.
  Android reports those devices as inoperable until their display exists.
- Any real touch screen on a device.
