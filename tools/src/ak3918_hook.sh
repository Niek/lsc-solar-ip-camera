#!/bin/sh
trap '' HUP
umask 077
SD=/tmp/sdcard
BIN="$SD/custom/bin"
LOGDIR="$SD/logs"
RUN=/tmp/lsc-camera-hook
KEEP_AWAKE=0
[ -f "$SD/custom/config.sh" ] && . "$SD/custom/config.sh"
mkdir -p "$LOGDIR"
mkdir "$RUN" || exit 0

log() { echo "$*" >> "$LOGDIR/ak3918.log"; }
. "$SD/custom/scripts/onvif.sh"

# The Wi-Fi chip can stop getting one traffic class through while it stays
# associated (issue #3); a reboot makes it associate again. Act only after the
# router has answered once, so a router that ignores ping never causes a reboot.
wifi_watchdog() {
    armed=0 failed=0
    while sleep 15; do
        while read -r iface destination gw _; do
            [ "$iface" = iot0 ] && [ "$destination" = 00000000 ] && [ "$gw" != 00000000 ] && break
        done < /proc/net/route || continue
        a=${gw#??????} b=${gw#????} c=${gw#??} d=${gw%??????}
        router=$((0x$a)).$((0x${b%??})).$((0x${c%????})).$((0x$d))
        # BusyBox ping -c 1 sends a single packet, so count failed checks.
        if ping -c 1 -W 3 "$router" >/dev/null 2>&1; then
            [ "$armed" = 1 ] || log "Watching router $router"
            armed=1 failed=0
        elif [ "$armed" = 1 ] && [ $((failed += 1)) -ge 4 ]; then
            log "Router $router silent for 4 checks at uptime $(cat /proc/uptime), rebooting to rejoin Wi-Fi"
            sync
            /sbin/reboot
            sleep 60
        fi
    done
}

if [ "$KEEP_AWAKE" = 1 ] && [ -x "$BIN/ak3918_keep_awake" ]; then
    {
        printf 'Keep-awake hook at uptime '
        cat /proc/uptime
        "$BIN/ak3918_keep_awake" || echo 'Keep-awake could not be verified.'
    } > "$LOGDIR/keep-awake.log" 2>&1
    sync
    wifi_watchdog </dev/null >/dev/null 2>&1 &
fi
"$BIN/rtsp_server" </dev/null > "$LOGDIR/rtsp_server.log" 2>&1 &
"$SD/custom/scripts/start_ssh.sh" "$SD" </dev/null > "$LOGDIR/ssh.log" 2>&1 &
start_onvif iot0 LSC%20Solar%202K
