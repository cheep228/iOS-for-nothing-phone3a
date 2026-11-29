#!/system/bin/sh
# After every Android boot: undo v1/v2.0 leftovers, and if the previous boot
# was iOS (its kernel log is in pstore), keep that log for debugging.
MODDIR=${0%/*}
DATA=/data/adb/ios_switch
mkdir -p "$DATA"
until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 5; done
sh "$MODDIR/common.sh" remove >/dev/null 2>&1
sh "$MODDIR/common.sh" migrate >/dev/null 2>&1
if grep -q 'SWEET' /sys/fs/pstore/console-ramoops* 2>/dev/null; then
	date '+%F %T' > "$DATA/last_ios"
	cat /sys/fs/pstore/console-ramoops* > "$DATA/last-ios-log.txt" 2>/dev/null
	echo "$(date '+%F %T') вернулись в Android после iOS, лог: $DATA/last-ios-log.txt" >> "$DATA/switch.log"
fi
# .ipa queue: if iOS installed it, keep the report and empty the queue
sh "$MODDIR/ipa.sh" after_ios >/dev/null 2>&1
rm -f "$DATA/booting"
