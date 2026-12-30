# coco

coco is an experimental C and C++ preprocessor written in [Blood](https://github.com/anomalyco/blood) for local Android NDK builds backed by stock [sccache](https://github.com/mozilla/sccache).

With direct mode off, stock `sccache` runs `clang -E` to compute a cache key. Clang expands the same headers for each source file, even when the compiled objects are already cached. coco handles `-E` with workers that share parsed headers and return a 32-character fingerprint instead of expanded text.

**Use coco only for trusted local builds.** It targets Android API 24 with NDK `27.1.12297006`. A distributed compiler needs expanded source on a miss, and a fingerprint cannot supply it.

## How coco works

The launcher `pulse.py` wraps one build. It starts six `preprocess` workers per ABI (`arm64-v8a`, `armeabi-v7a`, `x86`, and `x86_64`) and a private `sccache` server. It sets `SCCACHE_DIRECT=false` so `sccache` skips its direct-mode manifests.

When CMake calls `bin/sccache`, the wrapper passes `bin/driver` or `bin/driver++` to stock `sccache` in place of Clang. For each compile, `sccache` invokes the driver with `-E`. A worker walks the source and its includes, writes the dependency file Ninja needs, and returns an XXH3-128 fingerprint.

`sccache` uses that fingerprint to look up the object or precompiled header (PCH). On a hit, `sccache` restores the output without running Clang. Only a miss invokes the driver with `-c`. NDK Clang compiles the original inputs, and `sccache` stores the result.

Each ABI pool shares parsed headers, digests, and macro results in memory for one build. The workers stop when the command exits. Compiled objects and PCHs persist on disk in `cache-v1/`.

## Build and verify

Use a Linux x86-64 build host with AVX2 and AVX-512 (`avx512f`, `avx512bw`, `avx512dq`, `avx512vl`). Choose a short, writable checkout path. Linux caps Unix socket paths at 107 bytes.

Install these tools:

- Blood `0.0.25` and Python 3.11 or later.
- Clang and LLVM 18 with Clang development headers at `/usr/lib/llvm-18/include`.
- Android NDK `27.1.12297006` (Clang build `12285214`).
- Stock `sccache` `0.23.0`. Put `blood` and `sccache` on `PATH` and leave coco's `bin/` off it.

Set `ANDROID_HOME` to your Android SDK directory. From the coco repository root, run:

```sh
export PP_NDK_BIN="$ANDROID_HOME/ndk/27.1.12297006/toolchains/llvm/prebuilt/linux-x86_64/bin"
export PATH="/usr/lib/llvm-18/bin:$PATH"
(cd src && blood check && blood test --release --guard && blood build --release -o preprocess)
bash compile-profiles.sh arm64-v8a armeabi-v7a x86 x86_64
python3 test_keys.py
python3 check_local.py
```

`compile-profiles.sh` copies the `arm64-v8a` worker from `src/` and builds workers for the other three ABIs. `test_keys.py` uses a non-executable compiler fixture so any Clang call fails. It checks concurrent requests, flag order, PCH inputs, `__has_include`, and edits that preserve file sizes and timestamps.

`check_local.py` builds an `arm64-v8a` PCH and its consumer five times through `pulse.py`, NDK `clang++`, and stock `sccache`. The test changes a nested macro before the third build and reverts it before the fifth. Expect **0, 2, 0, 2, 2** cache hits. Each object must match a clean Clang compile without a PCH.

## Run a local Android build

Set `COCO` to the repository's absolute path and keep `PP_NDK_BIN` set. From your Android project directory, run:

```sh
python3 "$COCO/pulse.py" ./gradlew --no-daemon --build-cache \
	--init-script "$COCO/local.init.gradle" :app:bundleRelease
```

`local.init.gradle` sets both CMake compiler launchers to the bare name `sccache` so the build finds `bin/sccache` on the `PATH` set by `pulse.py`. Use `--no-daemon` to avoid reusing a Gradle daemon across builds.

A second Gradle build may be up-to-date and skip native compilation without testing cache hits. Run `check_local.py` to exercise real restores from `cache-v1/`.

## Cache correctness and constraints

The fingerprint covers the worker and compiler binaries, input PCHs, the source path, include probes, and preprocessing arguments except `-MF` and `-MT` and their values. Workers also hash the raw bytes of every file they visit. This catches macro edits in a PCH even when the expanded header emits no text. Editing a comment or an inactive branch can also cause a miss.

Workers use XXH3-128, a non-cryptographic hash. The vendored [xxHash 0.8.3 header](src/xxhash.h) includes its BSD 2-Clause license.

- Run one build at a time per coco checkout. Keep inputs and include directories stable during the build. Start a new `pulse.py` for each build so workers see edits.
- Build PCHs before consumers and pass `-Xclang -fno-pch-timestamp` so timestamps do not invalidate consumer keys.
- Pass absolute source paths with `-MD`, `-MF`, and `-MT`. A changed key helps only when Ninja schedules the compile from those dependency files.
- Use only `$PP_NDK_BIN/clang` or `$PP_NDK_BIN/clang++` targeting Android API 24 on those four ABIs. Other compilers or targets exit 64.
- Avoid Clang modules, compiler plugins, environment-supplied include paths, and files containing `__DATE__`, `__TIME__`, or `__TIMESTAMP__`.
- Check new flag combinations against clean Clang builds so workers match Clang conditionals and include search paths.
