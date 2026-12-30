#!/bin/bash
set -euo pipefail
lab=$PWD
src=$lab/src
for abi in "$@"; do
  dst=$lab/profiles/$abi
  mkdir -p "$dst"
  case "$abi" in
    arm64-v8a) cp "$src/preprocess" "$dst/"; continue ;;
    armeabi-v7a) target=armv7-none-linux-androideabi24; triple=arm-linux-androideabi; arch='target == "arm" || target == "armv7" || target == "thumb" || target == "thumbv7"';;
    x86) target=i686-none-linux-android24; triple=i686-linux-android; arch='target == "i386" || target == "i486" || target == "i586" || target == "i686"';;
    x86_64) target=x86_64-none-linux-android24; triple=x86_64-linux-android; arch='target == "x86_64" || target == "amd64"';;
    *) exit 1 ;;
  esac
  export NDK_FLAGS="--target=$target"
  if [[ $abi == armeabi-v7a ]]; then NDK_FLAGS+=' -march=armv7-a -mthumb'; fi
  cp "$src"/{expr,lex,macros,package,share}.blood "$src/unix.c" "$src/xxhash.h" "$dst/"
  sed -e "s/aarch64-linux-android/$triple/g" -e "s/aarch64-none-linux-android24/$target/g" "$src/main.blood" > "$dst/main.blood"
  sed -e "s/target == \"aarch64\" || target == \"arm64\"/$arch/g" -e "s/aarch64-none-linux-android24/$target/g" "$src/profile.blood" | awk -v abi="$abi" 'abi=="x86_64" || !/__GLIBCXX_/' > "$dst/profile.blood"
  (cd "$dst"; python3 "$lab/generate_profile.py"; blood build --release -o preprocess)
  sha256sum "$dst/preprocess"
done
