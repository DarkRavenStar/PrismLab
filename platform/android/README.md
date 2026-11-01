# Android

PrismLab on Android is the same editor source (`source/editor/main.cpp`) built as `libmain.so` and started by SDL3's Java host.
The Java/Gradle project is generated, disposable and ignored: `build/android-host/<abi>/org.prismlab.editor/`.
Everything is driven by [tools/android.py](../../tools/android.py); nothing machine specific is stored in the repository.

## Baseline

Android 10 (minSdk 29), Vulkan 1.1; compileSdk and targetSdk 36.
The editor uses the SDL_Renderer backend (OpenGL ES 2 on the emulator) for now; the Vulkan renderer comes with the renderer stages.

## Commands

```
python -I tools/android.py doctor                 # what was found: SDK, NDK, JDK, AVD, Gradle home
python -I tools/android.py build --abi x86_64     # generate the host and build the debug APK (Gradle --offline)
python -I tools/android.py run                    # build, start the AVD headless, install, launch, read logcat, stop the emulator
```

Emulator runs are timing-sensitive: run them alone on the machine (the author wraps them in a private machine-lock tool).
Native only, without Gradle: `cmake --preset android-arm64` (or `android-x86_64`) with `ANDROID_NDK_HOME` set (`python -I tools/toolchains.py run android-arm64 -- cmake --build --preset android-arm64`).

## What `host` does

1. Runs SDL's `build-scripts/create-android-project.py` from the pinned SDL submodule (`thirdparty/sdl`) for package `org.prismlab.editor`.
2. Patches the generated `app/build.gradle` (each replacement is checked, so a changed SDL template fails loudly): SDK levels, discovered NDK version, ABI, `-DANDROID_STL=c++_shared`, and the CMake root pointed at this repository's `CMakeLists.txt`.
3. Writes `local.properties` with the discovered SDK (the global configuration stays untouched).

On Android the root CMake builds SDL as a shared library (the Java classes load `libSDL3.so`), the editor as `libmain.so`, and skips the CLI and the tests.

## Discovery

Environment variable first, then the `.tooling` folder next to the repository, then the usual install folders:
`ANDROID_HOME`/`ANDROID_SDK_ROOT`, `ANDROID_NDK_HOME`, `JAVA_HOME` (JDK 17 or 21; Eclipse Adoptium is scanned), `ANDROID_AVD_HOME`, `GRADLE_USER_HOME` (the Gradle build runs `--offline` from this cache).
Nothing is downloaded by these scripts. If Gradle needs a plugin that is not in the cache, the build fails; ask before downloading.

## Evidence

| Claim | Rung | Proof |
|---|---|---|
| x86_64 APK builds | level 3 | `tools/android.py build` exit 0 |
| Starts on the Android 16 (API 36) x86_64 emulator, renders 3 frames | level 4 | `build/android-logs/logcat-x86_64.txt`: SDL lines, `libSDL3.so` loaded, `rendered 3 frames: video driver android, renderer opengles2`, process alive |
| arm64-v8a | level 3 at most | built, never run (the emulator image is x86_64) |
| Real device | level 5 | not done |

The emulator is `PrismLab_API_36_ATD_x86_64`; it runs the app on API 36 although the baseline is API 29 (no API 29 system image is installed; installing one is a download and needs a go).
