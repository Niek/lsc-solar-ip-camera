#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
case "${1:-1k}" in
  1k) MODEL=1k ARCH=mipsel IMAGE="${DOCKER_IMAGE:-lsc-tuya-mipsel-builder:bookworm}" ;;
  2k|--ak3918) MODEL=2k ARCH=armel IMAGE="${DOCKER_IMAGE:-lsc-tuya-armel-builder:bookworm}" ;;
  *) printf 'Usage: %s [1k|2k]\n' "$0" >&2; exit 2 ;;
esac

cd "$ROOT"
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  printf 'Missing local toolchain image %s. Build it explicitly using tools/docker/%s-builder.Dockerfile.\n' \
    "$IMAGE" "$ARCH" >&2
  exit 1
fi

mkdir -p "build/$ARCH/bin"
sources=$(mktemp -d "build/$ARCH/sources.XXXXXX")
trap 'rm -rf "$sources"' EXIT
onvif_source="$sources/onvif_simple_server"
dropbear_source="$sources/dropbear"
for name in onvif_simple_server dropbear smolrtsp; do
  mkdir "$sources/$name"
  tar -xzf "vendor/sources/$name.tar.gz" -C "$sources/$name"
done
for name in slice99 metalang99 datatype99 interface99; do
  mkdir "$sources/$name"
  tar -xzf "vendor/sources/$name.tar.gz" --strip-components=1 -C "$sources/$name"
done
(cd "$onvif_source" && GIT_CEILING_DIRECTORIES="$ROOT/build/$ARCH" \
  git apply "$ROOT/tools/patches/onvif_simple_server-no-json-zlib.patch" \
            "$ROOT/tools/patches/onvif_simple_server-initial-event-state.patch")
(cd "$dropbear_source" && GIT_CEILING_DIRECTORIES="$ROOT/build/$ARCH" \
  git apply "$ROOT/tools/patches/dropbear-login-without-pty.patch" \
            "$ROOT/tools/patches/dropbear-camera-account.patch")

platform=()
if [[ -n "${DOCKER_PLATFORM:-}" ]]; then
  platform=(--platform "$DOCKER_PLATFORM")
fi
docker run -i --rm --pull=never --network none "${platform[@]}" -v "$ROOT:/work" -w /work \
  -e MODEL="$MODEL" -e ARCH="$ARCH" -e SOURCE_ROOT="$sources" "$IMAGE" sh -eu <<'BUILD'
bindir="$PWD/build/$ARCH/bin"
if [ "$MODEL" = 1k ]; then
  cc=mipsel-linux-gnu-gcc
  abi='-mips32r2 -mabi=32'
  sd=/tmp/mnt/sdcard
  source_flags=
  time_fix=
  for helper in aic_filter patch_stone_main; do
    "$cc" $abi -static -Os -s -Wall -Wextra -Werror -o "$bindir/$helper" "tools/src/$helper.c"
  done
else
  cc=arm-linux-gnueabi-gcc
  abi='-march=armv5te -mfloat-abi=soft'
  sd=/tmp/sdcard
  source_flags=-DSOURCE_AK3918
  time_fix="-Wl,--wrap=time $PWD/tools/src/ak3918_time.c"
  for helper in ak3918_keep_awake ak3918_motion; do
    "$cc" $abi -static -Os -s -Wall -Wextra -Werror -o "$bindir/$helper" "tools/src/$helper.c" $time_fix
  done
fi

# smolrtsp with only H.264, built from its sources like its CMake project does.
smol="$SOURCE_ROOT/smolrtsp"
smol_flags="-std=gnu99 -Os -ffunction-sections -fdata-sections -ftrack-macro-expansion=0
  -ffile-prefix-map=$SOURCE_ROOT/=
  -DSMOLRTSP_WITH_H264 -I$smol/include -I$SOURCE_ROOT/slice99
  -I$SOURCE_ROOT/metalang99/include -I$SOURCE_ROOT/datatype99 -I$SOURCE_ROOT/interface99"
smol_objects=
for src in $(cd "$smol" && find src -name '*.c' ! -name 'av1*' ! -name 'jpeg*' \
             ! -name h265.c ! -name h266.c | sort); do
  obj="$smol/$(echo "$src" | tr / _).o"
  "$cc" $abi $smol_flags -c -o "$obj" "$smol/$src"
  smol_objects="$smol_objects $obj"
done
"$cc" $abi -static -s -Wall -Wextra -Werror -Wl,--gc-sections $smol_flags $source_flags \
  -o "$bindir/rtsp_server" tools/src/rtsp_server.c $smol_objects $time_fix

"$cc" $abi -static -Os -s -Wall -Wextra -Werror "-DCAMERA_SD_ROOT=\"$sd\"" $source_flags \
  -o "$bindir/onvif_cgi_httpd" tools/src/onvif_cgi_httpd.c
(
  cd "$SOURCE_ROOT/dropbear"
  cat > localoptions.h <<'OPTIONS'
#define DROPBEAR_SVR_LOCALTCPFWD 0
#define DROPBEAR_SVR_REMOTETCPFWD 0
#define DROPBEAR_SVR_LOCALSTREAMFWD 0
#define DROPBEAR_SVR_REMOTESTREAMFWD 0
#define DROPBEAR_SVR_AGENTFWD 0
#define DROPBEAR_SFTPSERVER 0
#define DEFAULT_ROOT_PATH "/tmp/lsc-camera-ssh:/usr/sbin:/usr/bin:/sbin:/bin"
OPTIONS
  CC="$cc" CFLAGS="$abi -Os" LDFLAGS="-s" ./configure --host="${cc%-gcc}" \
    --enable-static --disable-zlib --disable-shadow --disable-lastlog \
    --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx --disable-loginfunc
  make -j"$(nproc)" PROGRAMS="dropbear dropbearkey scp" MULTI=1
  cp dropbearmulti "$bindir/"
)
cd "$SOURCE_ROOT/onvif_simple_server"
shared='-Os -ffunction-sections -fdata-sections -DHAVE_MBEDTLS -DLSC_ONVIF_NO_JSON -I. -Iezxml'
link="-static -s -Wl,--gc-sections $time_fix"
xml='ezxml_wrapper.c ezxml/ezxml.c'
"$cc" $abi $shared $link "-DCAMERA_SD_ROOT=\"$sd\"" -o "$bindir/onvif_simple_server" \
  onvif_simple_server.c device_service.c media_service.c media2_service.c ptz_service.c \
  events_service.c deviceio_service.c fault.c conf.c utils.c log.c $xml -lmbedcrypto -lpthread -lrt
"$cc" $abi $shared $link "-DCAMERA_SD_ROOT=\"$sd\"" -o "$bindir/wsd_simple_server" \
  wsd_simple_server.c utils.c log.c $xml -lmbedcrypto -lpthread -lrt
"$cc" $abi $shared $link "-DCAMERA_SD_ROOT=\"$sd\"" -o "$bindir/onvif_notify_server" \
  onvif_notify_server.c conf.c utils.c log.c $xml -lmbedcrypto -lpthread -lrt
file "$bindir"/*
BUILD
