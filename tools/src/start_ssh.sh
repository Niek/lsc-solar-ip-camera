#!/bin/sh
set -eu
umask 077

SD=$1
BIN="$SD/custom/bin"
DB="$BIN/dropbearmulti"
work=/tmp/lsc-camera-ssh
hostkey="$SD/ssh-lab-hostkey"

mkdir "$work"
ln -s "$DB" "$work/scp"
printf 'root::0:0:root:%s:/bin/sh\n' "$work" > "$work/passwd"

if [ -s "$hostkey" ]; then
    cp "$hostkey" "$work/hostkey"
else
    "$DB" dropbearkey -t ed25519 -f "$work/hostkey"
    cp "$work/hostkey" "$hostkey.new"
    mv "$hostkey.new" "$hostkey"
fi
chmod 600 "$work/hostkey"
"$DB" dropbearkey -y -f "$work/hostkey" | grep '^ssh-ed25519 ' > "$work/hostkey.pub"
if [ "$(cat "$hostkey.pub" 2>/dev/null || true)" != "$(cat "$work/hostkey.pub")" ]; then
    cp "$work/hostkey.pub" "$hostkey.pub.new"
    mv "$hostkey.pub.new" "$hostkey.pub"
fi
sync

exec "$DB" dropbear -E -F -B \
    -p 22 -P "$work/dropbear.pid" -r "$work/hostkey"
