#!/bin/sh
SD=/tmp/mnt/sdcard
LOGDIR="$SD/logs"
LOG="$LOGDIR/t23-entrypoint.log"
PATCHER="$SD/custom/bin/patch_stone_main"
STONE_LOW_POWER=1
[ -f "$SD/custom/config.sh" ] && . "$SD/custom/config.sh"

mkdir -p "$LOGDIR" >/dev/null 2>&1 || true
: > "$LOG" 2>/dev/null || LOG=/dev/null

log() {
    echo "[$(date +%Y-%m-%dT%H:%M:%S)] $*" >> "$LOG"
}

STONE_MAIN="$SD/factory/stone-main.bin"
STONE_MAIN_TMP="$STONE_MAIN.tmp"
STONE_SOURCE_MD5="$STONE_MAIN.source.md5"
STONE_PATCH_MODE="$STONE_MAIN.mode"
STOCK_STONE_MAIN=/stone/main
EARLY_STOCK_STONE_MAIN=/stone/.lsc-stock-main
STONE_RUN="$STONE_MAIN"
AIC_FILTER_SECONDS=90
LOW_POWER_MOTION_HOLD_SECONDS=30
LOW_POWER_MOTION_REPULSE_SECONDS=10
LOG_MAX_BYTES=262144
LOG_PRUNE_INTERVAL_SECONDS=60

echo t23-entrypoint-start > /dev/console
log "start"
log "stone low power=$STONE_LOW_POWER"
for run_log in stone-main.log ssh.log aic_filter.log stream_relay.log onvif_httpd.log wsd_simple_server.log onvif_simple_server.log onvif_notify_server.log video_motion.log pir_motion.log; do
    : > "$LOGDIR/$run_log" 2>/dev/null || true
done
log "reset per-run logs"

prune_runtime_logs() {
    for run_log in "$LOGDIR"/*.log "$SD/factory/main.log"; do
        [ -f "$run_log" ] || continue
        size="$(stat -c %s "$run_log" 2>/dev/null || echo 0)"
        case "$size" in
            ""|*[!0-9]*) size=0 ;;
        esac
        if [ "$size" -gt "$LOG_MAX_BYTES" ]; then
            : > "$run_log" 2>/dev/null || continue
            log "pruned ${run_log##*/} at $size bytes"
        fi
    done
}

start_log_pruner() {
    (
        while true; do
            sleep "$LOG_PRUNE_INTERVAL_SECONDS"
            prune_runtime_logs
        done
    ) &
    log "started log pruner pid=$! max=$LOG_MAX_BYTES interval=$LOG_PRUNE_INTERVAL_SECONDS"
}

prune_runtime_logs

touch /config/fmode 2>> "$LOG" || true
sync
log "asserted /config/fmode"

start_aic_forward() {
    (
        helper="$SD/custom/bin/aic_filter"
        if [ ! -x "$helper" ]; then
            log "missing AIC filter helper: $helper"
            exit 0
        fi

        i=0
        while [ "$i" -lt "$AIC_FILTER_SECONDS" ]; do
            {
                echo "===== aic-filter round $i $(date +%Y-%m-%dT%H:%M:%S) ====="
                "$helper"
            } >> "$LOGDIR/aic_filter.log" 2>&1 || true
            i=$((i + 1))
            sleep 1
        done
        log "finished AIC TCP forward setup"
    ) &
    log "started AIC TCP forward pid=$!"
}

start_stream_relay() {
    helper="$SD/custom/bin/stone_dump_relay"
    if [ ! -x "$helper" ]; then
        log "missing stream relay helper: $helper"
        return
    fi

    if [ "$STONE_LOW_POWER" = "1" ]; then
        motion_bytes=0
    else
        motion_bytes=1
    fi

    log "starting stream relay byte_motion=$motion_bytes"
    echo stream-relay-start > /dev/console
    STONE_MOTION_BYTES="$motion_bytes" "$helper" >> "$LOGDIR/stream_relay.log" 2>&1 &
    log "started stream relay pid=$!"
}

. "$SD/custom/scripts/onvif.sh"


patch_stone() {
    if [ "$STONE_LOW_POWER" = "1" ]; then
        "$PATCHER" --keep-low-power "$@"
    else
        "$PATCHER" "$@"
    fi
}

prepare_stone_main() {
    stock_source="$STOCK_STONE_MAIN"
    if [ ! -x "$stock_source" ] && [ -x "$EARLY_STOCK_STONE_MAIN" ]; then
        stock_source="$EARLY_STOCK_STONE_MAIN"
        log "using early-linked stock Tuya executable at $stock_source"
    fi

    if [ ! -x "$stock_source" ]; then
        STONE_RUN="$STONE_MAIN"
        log "stock Tuya executable not found; using SD copy"
        [ -x "$STONE_MAIN" ]
        return
    fi

    # Prefer the current stock binary until a compatible SD copy has been
    # positively selected. A failed refresh must never launch a stale copy.
    STONE_RUN="$stock_source"
    stock_md5="$(md5sum "$stock_source" 2>> "$LOG")"
    stock_md5="${stock_md5%% *}"
    saved_md5="$(cat "$STONE_SOURCE_MD5" 2>/dev/null || true)"
    saved_mode="$(cat "$STONE_PATCH_MODE" 2>/dev/null || true)"
    if [ -n "$stock_md5" ] && [ "$stock_md5" = "$saved_md5" ] &&
       [ "$saved_mode" = "$STONE_LOW_POWER" ] && [ -x "$STONE_MAIN" ]; then
        if patch_stone "$STONE_MAIN" >> "$LOG" 2>&1; then
            STONE_RUN="$STONE_MAIN"
            log "reusing patched Tuya executable for stock md5=$stock_md5"
            return 0
        fi
        log "saved Tuya executable failed validation; rebuilding from stock"
    elif [ -n "$stock_md5" ]; then
        log "refreshing Tuya executable stock=$saved_md5/$stock_md5 mode=$saved_mode/$STONE_LOW_POWER"
    else
        log "could not calculate stock Tuya executable md5; validating a fresh copy"
    fi

    rm -f "$STONE_MAIN_TMP"
    if cp "$stock_source" "$STONE_MAIN_TMP" 2>> "$LOG" &&
       patch_stone "$STONE_MAIN_TMP" >> "$LOG" 2>&1; then
        chmod 755 "$STONE_MAIN_TMP" 2>> "$LOG" || true
        if mv -f "$STONE_MAIN_TMP" "$STONE_MAIN" 2>> "$LOG"; then
            if [ -n "$stock_md5" ]; then
                printf "%s\n" "$stock_md5" > "$STONE_SOURCE_MD5" 2>> "$LOG" || true
            fi
            printf "%s\n" "$STONE_LOW_POWER" > "$STONE_PATCH_MODE" 2>> "$LOG" || true
            sync
            STONE_RUN="$STONE_MAIN"
            log "installed patched Tuya executable from current stock firmware"
            return 0
        fi
        log "could not install patched Tuya executable; keeping current stock executable"
    fi

    rm -f "$STONE_MAIN_TMP"
    log "using current stock Tuya executable unmodified"
    log "local shell and RTSP relay still launch; stream and ONVIF snapshot availability may vary"
    return 0
}

start_pir_motion_watcher() {
    if [ "$STONE_LOW_POWER" != "1" ]; then
        log "PIR log motion watcher disabled"
        return
    fi

    (
        notify_dir="/tmp/onvif_notify_server"
        motion_file="$notify_dir/motion_alarm"
        src="$LOGDIR/stone-main.log"
        out="$LOGDIR/pir_motion.log"
        motion_until=0
        repulse_at=0
        offset=0
        partial=

        mkdir -p "$notify_dir" >/dev/null 2>&1 || true
        echo "[$(date +%Y-%m-%dT%H:%M:%S)] watcher start hold=$LOW_POWER_MOTION_HOLD_SECONDS" >> "$out"

        # Follow the log through a descriptor that keeps its read position, so
        # each pass reads only new lines. BusyBox here has no tail. offset
        # counts consumed bytes to notice when the log pruner truncates it.
        : >> "$src"
        exec 3< "$src"
        while true; do
            size="$(stat -c %s "$src" 2>/dev/null || echo 0)"
            if [ "$size" -lt "$offset" ]; then
                exec 3< "$src"
                offset=0
                partial=
            fi

            now="$(date +%s 2>/dev/null || echo 0)"
            if [ "$motion_until" -gt 0 ] && [ "$now" -ge "$motion_until" ]; then
                rm -f "$motion_file" 2>/dev/null || true
                motion_until=0
                repulse_at=0
                echo "[$(date +%Y-%m-%dT%H:%M:%S)] motion-off" >> "$out"
            fi
            if [ "$repulse_at" -gt 0 ] && [ "$now" -ge "$repulse_at" ] && [ "$motion_until" -gt "$now" ] && [ -f "$motion_file" ]; then
                rm -f "$motion_file" 2>/dev/null || true
                sleep 1
                : > "$motion_file" 2>/dev/null || true
                repulse_at=$((now + LOW_POWER_MOTION_REPULSE_SECONDS))
                echo "[$(date +%Y-%m-%dT%H:%M:%S)] motion-repulse" >> "$out"
            fi

            while true; do
                # A line still being written reads as a fragment without its
                # newline; keep it until the rest arrives.
                if ! IFS= read -r line <&3; then
                    offset=$((offset + ${#line}))
                    partial="$partial$line"
                    break
                fi
                offset=$((offset + ${#line} + 1))
                line="$partial$line"
                partial=
                case "$line" in
                    *">pir evt<"*|*"pir:1("*)
                        ;;
                    *"event="*)
                        event="${line#*event=}"
                        event="${event%%[!0-9]*}"
                        [ -n "$event" ] && [ "$((event & 2))" -ne 0 ] || continue
                        ;;
                    *)
                        continue
                        ;;
                esac

                now="$(date +%s 2>/dev/null || echo 0)"
                if [ "$motion_until" -le "$now" ] || [ ! -f "$motion_file" ]; then
                    : > "$motion_file" 2>/dev/null || true
                    repulse_at=$((now + LOW_POWER_MOTION_REPULSE_SECONDS))
                    echo "[$(date +%Y-%m-%dT%H:%M:%S)] motion-on $line" >> "$out"
                fi
                motion_until=$((now + LOW_POWER_MOTION_HOLD_SECONDS))
            done
            sleep 1
        done
    ) &
    log "started PIR log motion watcher pid=$!"
}

start_stone_main() {
    if [ ! -x "$PATCHER" ]; then
        log "missing patcher: $PATCHER"
    fi
    prepare_stone_main || log "could not prepare current stock Tuya executable"

    if [ -x "$STONE_RUN" ]; then
        "$STONE_RUN" >> "$LOGDIR/stone-main.log" 2>&1 &
        log "started Tuya stone main path=$STONE_RUN pid=$!"
    else
        log "missing executable STONE_RUN=$STONE_RUN"
        echo missing-stone-main > /dev/console
    fi
}

"$SD/custom/scripts/start_ssh.sh" "$SD" </dev/null >> "$LOGDIR/ssh.log" 2>&1 &
start_stone_main
sleep 2
start_stream_relay
start_onvif wlan0 LSC%20Outdoor%20Camera motion
start_pir_motion_watcher
start_aic_forward
start_log_pruner

wait
