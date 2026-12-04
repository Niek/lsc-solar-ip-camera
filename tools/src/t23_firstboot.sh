#!/bin/sh
SD=/tmp/mnt/sdcard
LOGDIR="$SD/logs"
LOG="$LOGDIR/firstboot.log"
PATCHER="$SD/custom/bin/patch_stone_main"
DST="$SD/factory/stone-main.bin"
TMP="$DST.tmp"
SOURCE_MD5="$DST.source.md5"
PATCH_MODE="$DST.mode"
STONE_LOW_POWER=1
[ -f "$SD/custom/config.sh" ] && . "$SD/custom/config.sh"

mkdir -p "$LOGDIR" "$SD/factory" >/dev/null 2>&1 || true
: > "$LOG" 2>/dev/null || LOG=/dev/null

log() {
    echo "[$(date +%Y-%m-%dT%H:%M:%S)] $*" >> "$LOG"
}

fail() {
    log "FAILED: $*"
    echo firstboot-failed > /dev/console
    exit 1
}

find_stone_exe() {
    for exe in /proc/[0-9]*/exe; do
        [ -r "$exe" ] || continue
        patch_stone --check "$exe" >/dev/null 2>&1 && {
            echo "$exe"
            return 0
        }
    done
    return 1
}

patch_stone() {
    if [ "$STONE_LOW_POWER" = "1" ]; then
        "$PATCHER" --keep-low-power "$@"
    else
        "$PATCHER" "$@"
    fi
}

echo firstboot-start > /dev/console
log "start"

if [ -f "$SD/tuya.dat" ]; then
    rm -f "$SD/tuya.dat" 2>> "$LOG" || fail "could not consume tuya.dat trigger"
    sync
    log "consumed tuya.dat trigger"
fi

[ -x "$PATCHER" ] || fail "missing patcher: $PATCHER"
log "stone low power=$STONE_LOW_POWER"

src="$(find_stone_exe)" || fail "could not find running Tuya executable via /proc"
log "copying Tuya executable from $src"
rm -f "$TMP"
cp "$src" "$TMP" 2>> "$LOG" || fail "copy failed from $src"
patch_stone "$TMP" >> "$LOG" 2>&1 || fail "patch failed"
chmod 755 "$TMP" 2>> "$LOG" || true
mv -f "$TMP" "$DST" 2>> "$LOG" || fail "move failed"
source_md5="$(md5sum "$src" 2>> "$LOG")"
source_md5="${source_md5%% *}"
if [ -n "$source_md5" ]; then
    printf "%s\n" "$source_md5" > "$SOURCE_MD5" 2>> "$LOG" || true
    log "recorded stock executable md5=$source_md5"
fi
printf "%s\n" "$STONE_LOW_POWER" > "$PATCH_MODE" 2>> "$LOG" || true
sync
log "wrote patched $DST"

touch /config/fmode 2>> "$LOG" || fail "could not set /config/fmode"
sync
log "set /config/fmode; rebooting into factory bootstrap"
echo firstboot-reboot > /dev/console
reboot
