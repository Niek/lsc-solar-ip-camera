#!/bin/sh
trap '' HUP
umask 077
SD=/tmp/sdcard
BIN="$SD/custom/bin"
LOGDIR="$SD/logs"
RTSP=/tmp/lsc2k-rtsp
KEEP_AWAKE=0
[ -f "$SD/custom/config.sh" ] && . "$SD/custom/config.sh"
mkdir -p "$LOGDIR"
mkdir "$RTSP" || exit 0

log() { echo "$*" >> "$LOGDIR/ak3918.log"; }
. "$SD/custom/scripts/onvif.sh"

if [ "$KEEP_AWAKE" = 1 ] && [ -x "$BIN/ak3918_keep_awake" ]; then
    {
        printf 'Keep-awake hook at uptime '
        cat /proc/uptime
        "$BIN/ak3918_keep_awake" || echo 'Keep-awake could not be verified.'
    } > "$LOGDIR/keep-awake.log" 2>&1
    sync
fi
"$BIN/lsc2k-h264" --service </dev/null > "$RTSP/status.log" 2>&1 &
"$SD/custom/scripts/start_ssh.sh" "$SD" </dev/null > "$LOGDIR/ssh.log" 2>&1 &
start_onvif iot0 LSC%20Solar%202K
