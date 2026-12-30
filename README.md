# coco

coco is an experimental C and C++ preprocessor written in [Blood](https://github.com/anomalyco/blood) for local Android NDK builds. Its launcher, `pulse.py`, runs a pool of workers for one build. The workers share header data in memory and give stock [sccache](https://github.com/mozilla/sccache) a 32-character fingerprint instead of sending it the expanded source.

On a cache hit, sccache restores the object without running Clang for that source file. On a miss, Clang compiles the original inputs. The workers also write the dependency files Ninja needs to schedule later builds.

**Use this prototype only for trusted local builds.** It targets Android API 24 with a specific NDK version. A distributed compiler needs the actual preprocessed source. A fingerprint alone cannot supply it.

## Build and test

Use a short, writable checkout path on Linux x86-64. Linux limits Unix socket paths to 107 bytes. The workers require AVX2 and AVX-512 F, BW, DQ, and VL on the build host.

Install Blood 0.0.25, Python 3.11 or later, Clang and LLVM 18, the Clang 18 development headers, Android NDK 27.1.12297006, and sccache 0.23.0. Put `blood` and stock `sccache` on `PATH`. The profile generator reads Clang headers from `/usr/lib/llvm-18/include`.

Set `ANDROID_HOME` to your Android SDK directory. From the repository root, run:

```sh
export PP_NDK_BIN="$ANDROID_HOME/ndk/27.1.12297006/toolchains/llvm/prebuilt/linux-x86_64/bin"
export PATH="/usr/lib/llvm-18/bin:$PATH"
(cd src && blood check && blood test --release --guard && blood build --release -o preprocess)
bash compile-profiles.sh arm64-v8a armeabi-v7a x86 x86_64
python3 test_keys.py
python3 check_local.py
```

`test_keys.py` checks concurrent requests, include probes, and edits that preserve file sizes and timestamps. It uses a non-executable compiler fixture so a call to Clang would fail.

`check_local.py` builds an ARM64 precompiled header (PCH) and its consumer five times. It changes a nested macro, repeats the build, then reverts the edit. Expect **0, 2, 0, 2, 2** cache hits. Every object must match a clean Clang compile without a PCH.

## Run a local Android build

Set `COCO` to the absolute path of this repository. Keep `PP_NDK_BIN` set. From the Android project directory, run:

```sh
python3 "$COCO/pulse.py" ./gradlew --no-daemon --build-cache \
	--init-script "$COCO/local.init.gradle" :app:bundleRelease
```

The Gradle init script sets both CMake compiler launchers to `sccache`. Use the bare name so the wrapper on the child process's `PATH` handles the request. The launcher starts six workers per ABI, disables direct manifests with `SCCACHE_DIRECT=false`, and keeps cached objects in `cache-v1/`. It stops the workers and its private sccache server when the command exits.

Run one build per checkout at a time. Keep files and include directories stable once the workers read them. Generate PCHs before their consumers. Start a new launcher for each build so that workers see edits between builds.

## Cache correctness

The fingerprint covers raw input bytes, the compiler and worker binaries, input PCHs, arguments, include paths, and `__has_include` results. A macro can change a PCH even when the expanded header emits no text. Hashing the raw header catches that change. Comments and inactive branches can also cause misses.

The workers must discover the same dependencies as Clang. Check new flag combinations against clean builds. Use absolute input paths, `-MD` dependency files, and `-Xclang -fno-pch-timestamp` for PCHs. Avoid Clang modules, compiler plugins, environment-supplied include paths, and time-dependent macros. A changed key can only help if Ninja schedules the command.

The workers use XXH3-128, a noncryptographic hash. The vendored [xxHash 0.8.3 header](src/xxhash.h) includes its BSD 2-Clause license.
