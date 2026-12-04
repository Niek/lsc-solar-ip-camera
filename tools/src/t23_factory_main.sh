#!/bin/sh
SD=/tmp/mnt/sdcard
LOG="$SD/factory/main.log"
ENTRYPOINT="$SD/custom/scripts/entrypoint_t23.sh"
EARLY_STOCK=/stone/.lsc-stock-main

# rcS starts this hook in the background and then unlinks /stone/main.  Take
# an immediate hard link before doing any SD-card I/O so the entrypoint can
# validate and patch the firmware that actually booted after an OTA.
if [ -x /stone/main ]; then
    if ln /stone/main "$EARLY_STOCK" 2>/dev/null; then
        EARLY_STOCK_STATUS=linked
    elif cp /stone/main "$EARLY_STOCK" 2>/dev/null; then
        chmod +x "$EARLY_STOCK" 2>/dev/null || true
        EARLY_STOCK_STATUS=copied
    else
        EARLY_STOCK_STATUS=failed
    fi
else
    EARLY_STOCK_STATUS=missing
fi

mkdir -p "$SD/factory" "$SD/logs" "$SD/custom/scripts" >/dev/null 2>&1 || true
: > "$LOG" 2>/dev/null || LOG=/dev/null
echo factory-main-bootstrap > /dev/console
echo factory-main-bootstrap >> "$LOG"
echo "early-stock-$EARLY_STOCK_STATUS" >> "$LOG"

if [ -f "$ENTRYPOINT" ]; then
    chmod +x "$ENTRYPOINT" 2>/dev/null || true
    exec /bin/sh "$ENTRYPOINT"
fi

echo "missing $ENTRYPOINT" >> "$LOG"
echo missing-entrypoint-t23 > /dev/console
while true; do
    sleep 3600
done
