# coco

coco is an experimental C and C++ preprocessor written in [Blood](https://github.com/anomalyco/blood) for local Android NDK builds backed by stock [sccache](https://github.com/mozilla/sccache).

With direct mode off, stock `sccache` runs `clang -E` to compute a cache key. Clang expands the same headers for each source file, even when the compiled objects are already cached. coco handles `-E` with workers that share parsed headers and return a 32-character fingerprint instead of expanded text.

**Use coco only for trusted local builds.** It targets Android API 24 with NDK `27.1.12297006`. A distributed compiler needs expanded source on a miss, and a fingerprint cannot supply it.

## How coco works

One `coco` executable launches the build, handles compiler calls, and runs 12 workers. All four Android ABIs share the pool: `arm64-v8a`, `armeabi-v7a`, `x86`, and `x86_64`. coco starts a private `sccache` server with `SCCACHE_DIRECT=false` so `sccache` skips its direct-mode manifests.

For the duration of the build, coco puts three symlinks to itself on the build's `PATH`. CMake calls `sccache`, and coco passes `driver` or `driver++` to stock `sccache` in place of Clang. For each compile, `sccache` invokes the driver with `-E`. A worker walks the source and its includes, writes the dependency file Ninja needs, and returns an XXH3-128 fingerprint.

`sccache` uses that fingerprint to look up the object or precompiled header (PCH). On a hit, `sccache` restores the output without running Clang. Only a miss invokes the driver with `-c`. NDK Clang compiles the original inputs, and `sccache` stores the result.

Workers share parsed headers and file digests for one build. A worker can reuse a header and all its nested includes when the macros, target features, and include searches it consulted still match. It replays the macro changes and adds the dependencies to the current source file's list. Idle workers read likely headers ahead of time and help hash large binaries.

When the command exits, coco stops the workers and server and removes the symlinks and sockets. Compiled objects and PCHs persist in `cache-v1/` beside the executable.

## Build and verify

Use a Linux x86-64 build host with BMI1, BMI2, POPCNT, AVX2, and AVX-512 (`avx512f`, `avx512bw`, `avx512dq`, `avx512vl`). Keep `coco` in a writable directory. Choose a short `TMPDIR` for the Unix sockets. Linux limits their paths to 107 bytes.

Install these tools:

- Blood `0.0.25`, Clang, and LLVM 18 to build the executable.
- Android NDK `27.1.12297006` (Clang build `12285214`).
- Stock `sccache` `0.23.0`. Put `blood` and `sccache` on `PATH`.
- Python 3.11 or later for the two integration tests below. Running coco requires no Python or shell wrappers.

Set `ANDROID_HOME` to your Android SDK directory. From the coco repository root, run:

```sh
export PP_NDK_BIN="$ANDROID_HOME/ndk/27.1.12297006/toolchains/llvm/prebuilt/linux-x86_64/bin"
export PATH="/usr/lib/llvm-18/bin:$PATH"
(cd src && blood check && blood test --release --guard && blood build --release -o ../coco)
python3 test_keys.py
python3 check_local.py
```

For faster driver startup, build a static executable. Set `BLOOD_MUSL_SYSROOT` to a sysroot with the x86-64 musl headers and libraries. On Debian, you can extract the `musl` and `musl-dev` packages into the same directory. Replace the `blood build` command above with `blood build --release --opt 3 --lto full --target x86_64-unknown-linux-musl -o ../coco`.

The executable includes all four target profiles from [profile.blood](src/profile.blood). Only maintainers regenerating these tables need `python3 generate_profile.py` and the Clang development headers at `/usr/lib/llvm-18/include`.

`test_keys.py` uses a non-executable compiler fixture so any Clang call fails. It checks ABI-specific includes, concurrent requests, flag order, PCH inputs, `__has_include`, and edits that preserve file sizes and timestamps.

`check_local.py` builds an `arm64-v8a` PCH and its consumer five times through `coco`, NDK `clang++`, and stock `sccache`. The test changes a nested macro before the third build and reverts it before the fifth. Expect **0, 2, 0, 2, 2** cache hits. Each object must match a clean Clang compile without a PCH.

## Run a local Android build

Set `COCO` to the repository's absolute path and keep `PP_NDK_BIN` set. From your Android project directory, run:

```sh
"$COCO/coco" ./gradlew --no-daemon --build-cache \
	--init-script "$COCO/local.init.gradle" :app:bundleRelease
```

`local.init.gradle` sets both CMake compiler launchers to the bare name `sccache`. This lets Ninja find the current build's symlink on `PATH`. Use `--no-daemon` to avoid reusing a Gradle daemon across builds.

A second Gradle build may be up-to-date and skip native compilation without testing cache hits. Run `check_local.py` to exercise real restores from `cache-v1/`.

## Cache correctness and constraints

The fingerprint covers the coco and compiler binaries, input PCHs, the source path, include probes, and preprocessing arguments except `-MF` and `-MT` and their values. Workers hash binaries in 1 MiB chunks and combine the digests in file order. Changing the coco executable causes a cache miss on the first build with the new binary.

Each header's fingerprint covers its raw bytes and the headers it selected. This catches macro edits in a PCH even when the expanded header emits no text. Editing a comment or an inactive branch can also cause a miss.

Because the fingerprint covers the original text, workers normally expand macros only in directives. If a condition or include expands `__COUNTER__`, the worker repeats the scan with full macro expansion. Earlier uses in ordinary code can change which header the compiler reads.

Workers use XXH3-128, a non-cryptographic hash. The vendored [xxHash 0.8.3 header](src/xxhash.h) includes its BSD 2-Clause license.

- Run one build at a time per coco checkout. Keep inputs and include directories stable during the build. Start a new `coco` process for each build so workers see edits.
- Build PCHs before consumers and pass `-Xclang -fno-pch-timestamp` so timestamps do not invalidate consumer keys.
- Pass absolute source paths with `-MD`, `-MF`, and `-MT`. A changed key helps only when Ninja schedules the compile from those dependency files.
- Use only `$PP_NDK_BIN/clang` or `$PP_NDK_BIN/clang++` targeting Android API 24 on those four ABIs. Other compilers or targets exit 64.
- Avoid Clang modules, compiler plugins, environment-supplied include paths, and files containing `__DATE__`, `__TIME__`, or `__TIMESTAMP__`.
- Check new flag combinations against clean Clang builds so workers match Clang conditionals and include search paths.
