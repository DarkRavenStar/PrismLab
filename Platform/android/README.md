# Android

PrismLab on Android is the same editor source (`Source/Editor/main.cpp`) built as `libmain.so` and started by SDL3's Java host.
The Java/Gradle project is generated, disposable and ignored: `build/android-host/<abi>/org.prismlab.editor/`.
Everything is driven by [Tools/android.py](../../tools/android.py).
Nothing machine specific is stored in the repository.

## Baseline

The baseline is Android 10 (minSdk 29) and Vulkan 1.1.
compileSdk and targetSdk are 36.
For now the editor uses the SDL_Renderer backend, which is OpenGL ES 2 on the emulator.
The Vulkan renderer runs on Android only in the tool `prismlab_render`, which `Tools/android.py render` packages as a render-only APK.

## Commands

```
python -I Tools/android.py doctor                 # what was found: SDK, NDK, JDK, AVD, Gradle home
python -I Tools/android.py host --abi x86_64      # generate the Gradle host only
python -I Tools/android.py build --abi x86_64     # generate the host and build the debug APK (Gradle --offline)
python -I Tools/android.py run                    # build, start the AVD headless, install, launch, read logcat, stop the emulator
python -I Tools/android.py render                 # prismlab_render as a render-only APK: device caps and golden checks on the emulator
```

Emulator runs are timing-sensitive: run them alone on the machine.
For a native build without Gradle, configure with `python -I Tools/toolchains.py run android-arm64 -- cmake --preset android-arm64`.
The script finds the NDK, builds `metagen` for this machine and passes both to the preset.
Build with `python -I Tools/toolchains.py run android-arm64 -- cmake --build --preset android-arm64`.
For the emulator ABI, use `android-x86_64` in both places.

## What `host` does

1. Runs SDL's `build-scripts/create-android-project.py` from the pinned SDL submodule (`ThirdParty/sdl`) for package `org.prismlab.editor`.
2. Patches the generated `app/build.gradle`.
   It sets the SDK levels, the discovered NDK version, the ABI and `-DANDROID_STL=c++_shared`.
   It also points the CMake root at this repository's `CMakeLists.txt`.
   Each replacement is checked, so a changed SDL template fails the build.
3. Writes `local.properties` with the discovered SDK (the global configuration stays untouched).

On Android the root CMake builds SDL as a shared library, because the Java classes load `libSDL3.so`.
It builds the editor as `libmain.so` and skips the CLI and the tests.

## Discovery

Environment variable first, then the `.tooling` folder next to the repository, then the usual install folders:
- `ANDROID_HOME` or `ANDROID_SDK_ROOT`
- `ANDROID_NDK_HOME`
- `JAVA_HOME`: JDK 17 or 21. Eclipse Adoptium is scanned.
- `ANDROID_AVD_HOME`
- `GRADLE_USER_HOME`: the Gradle build runs `--offline` from this cache.

The scripts download nothing. If Gradle needs a plugin that is not in the cache, the build fails.

## Test status

| What | Status | How to check |
|---|---|---|
| x86_64 APK builds | builds | `Tools/android.py build` exit 0 |
| Starts on the Android 16 (API 36) x86_64 emulator, renders 3 frames | emulator | `build/android-logs/logcat-x86_64.txt`: SDL lines, `libSDL3.so` loaded, `rendered 3 frames: video driver android, renderer opengles2`, process alive |
| `prismlab_render` render-only APK on the x86_64 emulator, Vulkan | emulator: images compared with the goldens | `Tools/android.py render`; results and limits are in [PLATFORM_STATUS.md](../../docs/PLATFORM_STATUS.md) |
| arm64-v8a, translated on the API 36 x86_64 emulator | emulator: editor run and golden images | commands and results in [PLATFORM_STATUS.md](../../docs/PLATFORM_STATUS.md) |
| Real device | device | not tested yet |

`Tools/android.py` starts the virtual device (AVD) given with `--avd NAME`, or else one whose image runs the chosen ABI.
The emulator results above are from API 36 x86_64 images, although the baseline is API 29: no API 29 image has been run.
