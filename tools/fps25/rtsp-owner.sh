# Resolve the parent of the 2K toolkit's IPv4 RTSP listener. No pidfile needed.
# The optional proc root is for offline fixtures only.
rtsp_owner() (
    proc=${1:-/proc}
    inode=
    [ -r "$proc/net/tcp" ] || exit 1
    while read -r slot local_addr remote_addr state queues timers retr uid timeout candidate rest; do
        [ "${local_addr##*:}" = "216A" ] || continue
        [ "$state" = 0A ] && [ "$remote_addr" = 00000000:0000 ] || continue
        [ -z "$inode" ] || exit 1
        [ -n "$candidate" ] || exit 1
        [ "$candidate" -gt 0 ] 2>/dev/null || exit 1
        inode=$candidate
    done < "$proc/net/tcp"
    [ -n "$inode" ] || exit 1
    owner=
    for p in "$proc"/[0-9]*; do
        [ -r "$p/comm" ] || continue
        read -r name < "$p/comm" || continue
        [ "$name" = rtsp_server ] || continue
        [ "$(readlink "$p/exe" 2>/dev/null)" = /tmp/sdcard/custom/bin/rtsp_server ] || continue
        for fd in "$p"/fd/*; do
            [ "$(readlink "$fd" 2>/dev/null)" = "socket:[$inode]" ] || continue
            [ -z "$owner" ] || exit 1
            owner=${p##*/}
            break
        done
    done
    [ -n "$owner" ] || exit 1
    printf '%s\n' "$owner"
)
