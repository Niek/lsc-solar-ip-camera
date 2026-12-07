#!/usr/bin/env bash
# Run the accepted stock-board trial through the operator's pinned SSH setup.
set -euo pipefail
umask 077

if [[ $# -lt 3 || $1 != --run || ! $3 =~ ^root@[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    printf 'Usage: %s --run EVIDENCE_DIR root@CAMERA_IPV4 [SSH_OPTIONS ...]\n' "$0" >&2
    exit 2
fi
package=$(cd -- "$(dirname -- "$0")" && pwd)
owner_helper=$(cat "$package/rtsp-owner.sh")
python3 -c 'if not __debug__: raise SystemExit("Python optimization disables trial checks")'
build=${OUT:-"$package/build"}
evidence=$(cd -- "$2" && pwd)
target=$3
shift 3
ssh_base=(ssh -T -o BatchMode=yes -o StrictHostKeyChecking=yes -o ConnectTimeout=5 "$@")
direct() { timeout 12s "${ssh_base[@]}" "$target" "$@"; }

session=$(mktemp -d "$evidence/stock-fps25.XXXXXX")
sock=$(mktemp -d /tmp/lsc25-mux.XXXXXX)
mux=("${ssh_base[@]}" -S "$sock/ctl" "$target")
camera() { timeout 12s "${mux[@]}" "$@"; }
tag=${session##*.}
get="/tmp/m1-fixed25-get-$tag"
trial="/tmp/m1-fixed25-trial-$tag"
encoder="/tmp/m1-stock-encoder-rate-$tag"
printf '%s\n' "$get" "$trial" > "$session/paths.private"
printf 'Evidence directory: %s\n' "$session"
staged=()
encoder_attempted=0
sensor_attempted=0
keep=0

cleanup() {
    local rc=$? safe=1 file
    trap - EXIT HUP INT TERM
    if [[ $keep == 0 ]]; then
        if [[ $sensor_attempted == 1 ]]; then
            if ! direct "'$get'" </dev/null > "$session/rollback-profile.private"; then
                safe=0
            elif ! cmp -s "$session/original.private" "$session/rollback-profile.private"; then
                direct "'$trial' --restore" < "$session/original.private" &&
                    direct "'$get'" </dev/null > "$session/rollback-profile.private" &&
                    cmp -s "$session/original.private" "$session/rollback-profile.private" || safe=0
            fi
        fi
        if [[ $encoder_attempted == 1 ]]; then
            if direct "'$encoder' --check '$pid' '$tid'" </dev/null > "$session/encoder-rollback.private"; then
                if grep -Fq 'cache fps=25 ' "$session/encoder-rollback.private"; then
                    direct "'$encoder' --restore '$pid' '$tid' && '$encoder' --check '$pid' '$tid'" \
                        </dev/null >> "$session/encoder-rollback.private" || safe=0
                fi
                grep -Fq 'cache fps=15 ' "$session/encoder-rollback.private" || safe=0
            else
                safe=0
            fi
        fi
    fi
    if [[ $safe == 1 ]]; then
        for file in "${staged[@]}"; do
            camera "rm -f '$file' && test ! -e '$file'" </dev/null || rc=1
        done
    else
        printf 'Rollback not verified. The exact RAM tools and local evidence remain available.\n' >&2
        rc=1
    fi
    if [[ -S "$sock/ctl" ]]; then
        "${ssh_base[@]}" -S "$sock/ctl" -O exit "$target" </dev/null 2>/dev/null || true
    fi
    rmdir "$sock" || rc=1
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

for name in isp20-get isp20-trial stock-encoder-rate; do
    test -x "$build/$name"
done
"${ssh_base[@]}" -S "$sock/ctl" -M -N -f "$target" </dev/null
camera "$owner_helper"$'\n''for p in /proc/[0-9]*; do
    [ -r "$p/comm" ] || continue
    read -r n < "$p/comm" || continue
    [ "$n" = app_media ] || continue
    printf "OWNER %s\n" "${p##*/}"
    cat "$p/stat"
    grep "^TracerPid:" "$p/status"
    for t in "$p"/task/*; do
        [ -r "$t/comm" ] || continue
        read -r tn < "$t/comm" || continue
        case "$tn" in
            vth_0_0) printf "MAIN_THREAD %s\n" "${t##*/}" ;;
            mpp_md) printf "SETTER_THREAD %s\n" "${t##*/}" ;;
            *) continue ;;
        esac
        grep "^TracerPid:" "$t/status"
    done
done
r=$(rtsp_owner) && [ -r "/proc/$r/comm" ] &&
grep -Eq ":216A[[:space:]]+00000000:0000[[:space:]]+0A" /proc/net/tcp &&
grep "^MemAvailable:" /proc/meminfo' </dev/null > "$session/owner.private"
pid=$(awk '/^OWNER / {print $2}' "$session/owner.private")
tid=$(awk '/^SETTER_THREAD / {print $2}' "$session/owner.private")
[[ "$pid" =~ ^[0-9]+$ && "$tid" =~ ^[0-9]+$ ]]
test "$(grep -c '^MAIN_THREAD ' "$session/owner.private")" -eq 1
test "$(grep -c '^TracerPid:[[:space:]]*0$' "$session/owner.private")" -eq 3
test "$(awk '/^MemAvailable:/ {print $2}' "$session/owner.private")" -ge 3000
hash=$(direct "cat /proc/$pid/exe" </dev/null | sha256sum | cut -d' ' -f1)
test "$hash" = fe9df34bd7779bc74795af1e55af1ca45c30b83164f11b041531a66b063b4ac9

stage() {
    local file=$1 path=$2
    staged+=("$path")
    camera "umask 077; grep -q ' /tmp tmpfs ' /proc/mounts && set -C && cat > '$path' && chmod 500 '$path'" < "$file"
    camera "cat '$path'" </dev/null | cmp "$file" -
}
stage "$build/isp20-get" "$get"
stage "$build/isp20-trial" "$trial"
stage "$build/stock-encoder-rate" "$encoder"
camera "'$get'" </dev/null > "$session/original.private"
camera "'$get'" </dev/null > "$session/original-confirm.private"
cmp "$session/original.private" "$session/original-confirm.private"
test "$(wc -c < "$session/original.private")" -eq 1852
direct "'$encoder' --check '$pid' '$tid'" </dev/null | tee "$session/encoder-before.private"
grep -Fq 'cache fps=15 ' "$session/encoder-before.private"
encoder_attempted=1
direct "'$encoder' --apply '$pid' '$tid'" </dev/null | tee "$session/encoder-apply.private"
sensor_attempted=1
python3 -u "$package/run.py" "$session" "$package/sample.sh" "${mux[@]}" </dev/null
python3 - "$session/result.private.json" <<'PY'
import json
import sys
from pathlib import Path

result = json.loads(Path(sys.argv[1]).read_text())
if not all(result.get(field) for field in
           ("retained", "nominal_h264_25", "drops_unchanged", "venc_faults_unchanged")):
    raise SystemExit("Combined 25 fps validation did not pass")
PY
direct "'$encoder' --check '$pid' '$tid' && grep '^TracerPid:' '/proc/$pid/task/$tid/status'" \
    </dev/null | tee "$session/encoder-final.private"
grep -Fq 'cache fps=25 ' "$session/encoder-final.private"
grep -Eq '^TracerPid:[[:space:]]*0$' "$session/encoder-final.private"
keep=1
