identity() {
  printf 'IDENTITY %s\n' "$1"
  for p in /proc/[0-9]*; do
    [ -r "$p/comm" ] || continue
    read -r name < "$p/comm" || continue
    case "$name" in
      app_media|app_boot|app_watchdog|check_sleep.sh|dropbear)
        printf 'PROC %s %s\n' "${p##*/}" "$name"
        if [ "$name" = app_media ]; then
          grep '^TracerPid:' "$p/status"
          for t in "$p"/task/*; do
            [ -r "$t/comm" ] || continue
            read -r tn < "$t/comm" || continue
            if [ "$tn" = vth_0_0 ]; then
              printf 'MAIN_THREAD %s\n' "${t##*/}"
              grep '^TracerPid:' "$t/status"
            fi
          done
          ls -l "$p/fd" 2>/dev/null | grep -E '/dev/(venc|video|isp)' | while IFS= read -r line; do printf 'FD %s\n' "$line"; done
        fi
        ;;
    esac
  done
  if rtsp_pid=$(rtsp_owner); then
    if [ -r "/proc/$rtsp_pid/comm" ]; then
      printf 'RTSP_PID %s ' "$rtsp_pid"
      cat "/proc/$rtsp_pid/comm"
    fi
  fi
}
statistics() {
  printf 'SAMPLE_BEGIN %s ' "$1"
  cat /proc/uptime
  IFS= read -r cpu < /proc/stat && printf '%s\n' "$cpu"
  for node in /proc/umap/video0 /proc/umap/isp0 /proc/umap/bridge /proc/venc/stat; do
    printf 'NODE %s\n' "$node"
    if [ -r "$node" ]; then
      count=0
      while IFS= read -r line; do
        printf '%s\n' "$line"
        count=$((count + 1))
        if [ "$node" = /proc/umap/isp0 ] && [ "$count" -ge 8 ]; then break; fi
        if [ "$count" -ge 220 ]; then printf 'READ_CAP 220\n'; break; fi
      done < "$node"
    else printf 'UNAVAILABLE\n'; fi
  done
  printf 'SAMPLE_END %s ' "$1"
  cat /proc/uptime
}
identity start
i=0
while [ "$i" -le 30 ]; do
  available=
  while read -r name value unit rest; do
    if [ "$name" = MemAvailable: ]; then available=$value; break; fi
  done < /proc/meminfo
  printf 'GUARD %s MemAvailable: %s kB\n' "$i" "$available"
  set -- MemAvailable: "$available"
  case "${2:-}" in ''|*[!0-9]*) printf 'STOP memory-unknown\n'; exit 3 ;; esac
  if [ "$2" -lt 2500 ]; then printf 'STOP memory-floor\n'; exit 4; fi
  case "$i" in 0|7|15|22|30) statistics "$i" ;; esac
  if [ "$i" -lt 30 ]; then sleep 2; fi
  i=$((i + 1))
done
identity end
