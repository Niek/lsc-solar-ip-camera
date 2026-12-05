#!/usr/bin/env bash
# Build the native 2K host server for the optional isolated loopback test.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="${1:-$ROOT/build/host/rtsp_server}"
mkdir -p "$(dirname "$out")"
out="$(cd "$(dirname "$out")" && pwd)/$(basename "$out")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for name in smolrtsp slice99 metalang99 datatype99 interface99; do
  mkdir "$tmp/$name"
  if [[ $name == smolrtsp ]]; then
    tar -xzf "$ROOT/vendor/sources/$name.tar.gz" -C "$tmp/$name"
  else
    tar -xzf "$ROOT/vendor/sources/$name.tar.gz" --strip-components=1 -C "$tmp/$name"
  fi
done
cc="${CC:-cc}"
smol="$tmp/smolrtsp"
flags=(-std=gnu99 -Os -ffunction-sections -fdata-sections -DSMOLRTSP_WITH_H264
       "-I$smol/include" "-I$tmp/slice99" "-I$tmp/metalang99/include"
       "-I$tmp/datatype99" "-I$tmp/interface99")
objects=()
while IFS= read -r src; do
  obj="$tmp/$(basename "$src").${#objects[@]}.o"
  "$cc" "${flags[@]}" -c "$src" -o "$obj"
  objects+=("$obj")
done < <(find "$smol/src" -name '*.c' ! -name 'av1*' ! -name 'jpeg*' ! -name h265.c ! -name h266.c | sort)
"$cc" "${flags[@]}" -DSOURCE_AK3918 -Wall -Wextra -Werror -Wl,--gc-sections \
  -o "$out" "$ROOT/tools/src/rtsp_server.c" "${objects[@]}"
printf 'Built %s\n' "$out"
