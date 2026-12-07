# Sourced by the SD startup scripts; needs SD, LOGDIR and log().
# shellcheck shell=sh
start_onvif() {
    onvif_bin="$SD/custom/bin"
    onvif_root="$SD/custom/onvif"
    onvif_config="$onvif_root/onvif_simple_server.conf"

    if [ ! -x "$onvif_bin/onvif_cgi_httpd" ] ||
       [ ! -x "$onvif_bin/onvif_simple_server" ] || [ ! -f "$onvif_config" ]; then
        log "ONVIF files missing"
        return
    fi

    if [ "${3:-}" = motion ]; then
        # Subscriptions live in POSIX shared memory; the 2K has no /dev/shm.
        mkdir -p /dev/shm /tmp/onvif_notify_server
        rm -f /tmp/onvif_notify_server/motion_alarm
        "$onvif_bin/onvif_notify_server" -c "$onvif_config" \
            -t "$onvif_root/notify_files" -p /tmp/onvif_notify_server.pid -f \
            >> "$LOGDIR/onvif_notify_server.log" 2>&1 &
    fi
    "$onvif_bin/onvif_cgi_httpd" >> "$LOGDIR/onvif_httpd.log" 2>&1 &

    # The interface or multicast can come up after the SD hook.
    (
        attempts=0
        while [ "$attempts" -lt 45 ]; do
            if ps | grep '[w]sd_simple_server' >/dev/null 2>&1; then
                exit 0
            fi
            "$onvif_bin/wsd_simple_server" -i "$1" -x "http://%s:8899/onvif/device_service" \
                -m "$2" -n LSC -p /tmp/wsd_simple_server.pid -t "$onvif_root/wsd_files" -f \
                >> "$LOGDIR/wsd_simple_server.log" 2>&1 &
            pid=$!
            sleep 3
            if kill -0 "$pid" 2>/dev/null; then
                exit 0
            fi
            attempts=$((attempts + 1))
            sleep 2
        done
        log "ONVIF WS-Discovery failed after retries"
    ) &
}
