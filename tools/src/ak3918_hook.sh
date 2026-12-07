#!/bin/sh
trap '' HUP
umask 077
SD=/tmp/sdcard
BIN="$SD/custom/bin"
LOGDIR="$SD/logs"
RUN=/tmp/lsc-camera-hook
KEEP_AWAKE=0
WAKE_SECONDS=30
[ -f "$SD/custom/config.sh" ] && . "$SD/custom/config.sh"
mkdir -p "$LOGDIR"
mkdir "$RUN" || exit 0

log() { echo "$*" >> "$LOGDIR/ak3918.log"; }
. "$SD/custom/scripts/onvif.sh"

# In the default power mode the stock app sleeps about 25 s after booting.
# Hold it off for WAKE_SECONDS after the hook starts (at least 10 s, so the
# motion watcher can raise its event first) and while the motion event is on,
# plus 6 s so a recorder polling every 5 s sees the event end (at most until
# the stock 10-minute limit), then hand sleep back to the stock monitor.
hold_wake() {
    read -r up _ < /proc/uptime
    up=${up%.*}
    until=$((up + $1))
    [ "$1" -lt 10 ] && until=$((up + 10))
    while read -r up _ < /proc/uptime; do
        up=${up%.*}
        if [ -e /tmp/onvif_notify_server/motion_alarm ] && [ $((up + 6)) -gt "$until" ]; then
            until=$((up + 6))
        fi
        [ "$up" -lt 600 ] && [ "$up" -lt "$until" ] || break
        sleep 1
    done
    log "Wake ended at uptime $(cat /proc/uptime)"
    "$BIN/ak3918_keep_awake" --release >> "$LOGDIR/keep-awake.log" 2>&1
}
hold=0 wake=
if [ "$KEEP_AWAKE" = 1 ] && [ -x "$BIN/ak3918_keep_awake" ]; then
    {
        printf 'Keep-awake hook at uptime '
        cat /proc/uptime
        "$BIN/ak3918_keep_awake" || echo 'Keep-awake could not be verified.'
    } > "$LOGDIR/keep-awake.log" 2>&1
    sync
    wifi_watchdog </dev/null >/dev/null 2>&1 &
else
    # The Wi-Fi driver logs the MCU's boot status: 129 or 147 for the motion
    # sensor. ak3918_motion then raises the event until an ONVIF client pulls it.
    if dmesg | grep -Eq 'CMD_INIT_SYNC time [0-9]+, status (129|147),'; then
        wake=--wake
    fi
    log "Wake at uptime $(cat /proc/uptime)${wake:+ by the motion sensor}"
    if [ "$WAKE_SECONDS" -gt 0 ] 2>/dev/null && [ -x "$BIN/ak3918_keep_awake" ] &&
        "$BIN/ak3918_keep_awake" > "$LOGDIR/keep-awake.log" 2>&1; then
        hold=1
    fi
fi
"$BIN/rtsp_server" </dev/null > "$LOGDIR/rtsp_server.log" 2>&1 &
"$SD/custom/scripts/start_ssh.sh" "$SD" </dev/null > "$LOGDIR/ssh.log" 2>&1 &
start_onvif iot0 LSC%20Solar%202K motion
# app_media's motion and person detection results raise the ONVIF motion event.
"$BIN/ak3918_motion" ${wake:+"$wake"} </dev/null > "$LOGDIR/motion.log" 2>&1 &
if [ "$hold" = 1 ]; then
    hold_wake "$WAKE_SECONDS" </dev/null >/dev/null 2>&1 &
fi
