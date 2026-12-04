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
for name in onvif_simple_server dropbear; do
  mkdir "$sources/$name"
  tar -xzf "vendor/sources/$name.tar.gz" -C "$sources/$name"
done
if [[ "$MODEL" == 1k ]]; then
  mkdir "$sources/smolrtsp"
  tar -xzf vendor/sources/smolrtsp.tar.gz -C "$sources/smolrtsp"
  for name in slice99 metalang99 datatype99 interface99; do
    mkdir "$sources/$name"
    tar -xzf "vendor/sources/$name.tar.gz" --strip-components=1 -C "$sources/$name"
  done
fi
(cd "$onvif_source" && GIT_CEILING_DIRECTORIES="$ROOT/build/$ARCH" \
  git apply "$ROOT/tools/patches/onvif_simple_server-no-json-zlib.patch")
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
  for helper in aic_filter patch_stone_main; do
    "$cc" $abi -static -Os -s -Wall -Wextra -Werror -o "$bindir/$helper" "tools/src/$helper.c"
  done

  cmake -S "$SOURCE_ROOT/smolrtsp" -B "$SOURCE_ROOT/smolrtsp-build" \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DFETCHCONTENT_SOURCE_DIR_SLICE99="$PWD/$SOURCE_ROOT/slice99" \
    -DFETCHCONTENT_SOURCE_DIR_METALANG99="$PWD/$SOURCE_ROOT/metalang99" \
    -DFETCHCONTENT_SOURCE_DIR_DATATYPE99="$PWD/$SOURCE_ROOT/datatype99" \
    -DFETCHCONTENT_SOURCE_DIR_INTERFACE99="$PWD/$SOURCE_ROOT/interface99" \
    -DCMAKE_BUILD_TYPE=MinSizeRel -DSMOLRTSP_WITH_H264=ON \
    -DSMOLRTSP_WITH_H265=OFF -DSMOLRTSP_WITH_H266=OFF \
    -DSMOLRTSP_WITH_JPEG=OFF \
    -DSMOLRTSP_WITH_JPEGXS=OFF -DSMOLRTSP_WITH_AV1=OFF
  cmake --build "$SOURCE_ROOT/smolrtsp-build" --target smolrtsp -j"$(nproc)"
  "$cc" $abi -static -Os -s -Wall -Wextra -Werror -DSMOLRTSP_WITH_H264 \
    -I"$SOURCE_ROOT/smolrtsp/include" \
    -I"$SOURCE_ROOT/slice99" \
    -I"$SOURCE_ROOT/metalang99/include" \
    -I"$SOURCE_ROOT/datatype99" \
    -I"$SOURCE_ROOT/interface99" \
    -o "$bindir/stone_dump_relay" tools/src/stone_dump_relay.c \
    "$SOURCE_ROOT/smolrtsp-build/libsmolrtsp.a"
else
  cc=arm-linux-gnueabi-gcc
  abi='-march=armv5te -mfloat-abi=soft'
  sd=/tmp/sdcard
  "$cc" $abi -static -Os -s -Wall -Wextra -Werror \
    -o "$bindir/ak3918_keep_awake" tools/src/ak3918_keep_awake.c
fi

"$cc" $abi -static -Os -s -Wall -Wextra -Werror "-DCAMERA_SD_ROOT=\"$sd\"" \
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
link='-static -s -Wl,--gc-sections'
xml='ezxml_wrapper.c ezxml/ezxml.c'
"$cc" $abi $shared $link "-DCAMERA_SD_ROOT=\"$sd\"" -o "$bindir/onvif_simple_server" \
  onvif_simple_server.c device_service.c media_service.c media2_service.c ptz_service.c \
  events_service.c deviceio_service.c fault.c conf.c utils.c log.c $xml -lmbedcrypto -lpthread -lrt
"$cc" $abi $shared $link "-DCAMERA_SD_ROOT=\"$sd\"" -o "$bindir/wsd_simple_server" \
  wsd_simple_server.c utils.c log.c $xml -lmbedcrypto -lpthread -lrt
if [ "$MODEL" = 1k ]; then
  "$cc" $abi $shared $link "-DCAMERA_SD_ROOT=\"$sd\"" -o "$bindir/onvif_notify_server" \
    onvif_notify_server.c conf.c utils.c log.c $xml -lmbedcrypto -lpthread -lrt
fi
file "$bindir"/*
BUILD
