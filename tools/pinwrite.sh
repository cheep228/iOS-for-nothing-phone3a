#!/bin/bash
# Write a root image into the pinned iOS root file in Android /data, raw, by
# its extents, and read it back.
#   tools/pinwrite.sh MAPFILE IMAGE
# MAPFILE is the "pinfile map" output the ADT was built from (ROOT_EXTENTS).
# The map is taken again on the phone first and must be identical, so the
# blocks written are exactly the ones the kernel will use. The image goes
# gzip -1 over adb into tools/extwrite on the phone, which writes it to
# /dev/block/sda13 (userdata, under dm-default-key, FIEMAP offsets are 1:1)
# only inside the extents. Needs /data/local/tmp/{pinfile,extwrite}.
set -e
A=${ADB:-adb}
export MSYS_NO_PATHCONV=1
MAP=$1 IMG=$2
FILE=${PINFILE:-/data/volcano/iosroot.img}
DEV=/dev/block/sda13
[ -f "$MAP" ] && [ -f "$IMG" ] || { echo "usage: $0 MAPFILE IMAGE"; exit 2; }

now=$($A shell "su -c '/data/local/tmp/pinfile map $FILE'" | tr -d '\r')
if [ "$now" != "$(tr -d '\r' < "$MAP")" ]; then
	echo "extents of $FILE changed since $MAP, rebuild the ADT"; exit 1
fi
size=$(stat -c %s "$IMG")
[ $((size % 4096)) -eq 0 ] || { echo "image size not a multiple of 4096"; exit 1; }
total=$(awk '$1=="extents"{print $4}' "$MAP")
[ "$size" -le "$total" ] || { echo "image $size > file $total"; exit 1; }

$A push "$MAP" /data/local/tmp/pin.map >/dev/null
want=${WANT:-$(sha256sum "$IMG" | awk '{print $1}')}
echo "$(date +%T) writing $size bytes"
# su -c gives its command a TTY, not adb's stdin: the stream goes through a
# FIFO that the shell user fills and root drains.
F=/data/local/tmp/pin.fifo
$A shell "rm -f $F; mkfifo -m 666 $F; rm -f /data/local/tmp/pin.err"
$A shell "su -c 'gzip -dc < $F | /data/local/tmp/extwrite /data/local/tmp/pin.map $DEV 2>/data/local/tmp/pin.err'" &
wpid=$!
${GZ:-gzip} -1 -c "$IMG" | $A exec-in "cat > $F"
wait $wpid
$A shell "su -c 'cat /data/local/tmp/pin.err'; rm -f $F"
echo "$(date +%T) reading back"
got=$($A shell "su -c '/data/local/tmp/extwrite -r /data/local/tmp/pin.map $DEV $size | sha256sum'" | awk '{print $1}')
echo "image $want"
echo "disk  $got"
[ "$got" = "$want" ] && echo "OK, $size bytes written" || { echo "MISMATCH"; exit 1; }
