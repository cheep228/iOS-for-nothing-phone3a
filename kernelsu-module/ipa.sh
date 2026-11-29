#!/system/bin/sh
# iOS Switch v3.7: .ipa apps for iOS (universal for any Nothing Phone 3a).
#
#   ipa.sh status | add FILE | del NAME | clear | downloads | sync | after_ios
#   ipa.sh up_begin NAME | up_chunk NAME BASE64 | up_end NAME     (upload from the WebUI)
MODDIR=${0%/*}
[ -f "$MODDIR/module.prop" ] || MODDIR=/data/adb/modules/ios_switch
DATA=/data/adb/ios_switch
Q=$DATA/ipa
UP=$DATA/ipa-upload
ROOTIMG=/data/volcano/iosroot.img
DEV=$(readlink -f /dev/block/by-name/userdata)
BOX=$MODDIR/bin/ipabox
PIN=$MODDIR/bin/pinfile
MAP=$DATA/iosroot.map.now
INST_MAP=$DATA/iosroot.map.installed
mkdir -p "$Q" "$UP"

log() { echo "$(date '+%F %T') ipa: $*" >> "$DATA/switch.log"; echo "$*"; }
die() { log "ОШИБКА: $*"; exit 1; }

safe_name() {
	n=${1##*/}
	n=$(printf '%s' "$n" | tr -d '\n\r' | tr '/' '_')
	case "$n" in ''|.*) return 1 ;; esac
	printf '%s' "$n"
}

check_map() {
	[ -f "$ROOTIMG" ] || die "нет корня iOS $ROOTIMG"
	[ -b "$DEV" ] || die "нет раздела userdata"
	chmod 0755 "$BOX" "$PIN" 2>/dev/null
	"$PIN" map "$ROOTIMG" > "$MAP" 2>/dev/null || die "pinfile map не сработал"
	if [ -f "$INST_MAP" ] && ! cmp -s "$MAP" "$INST_MAP"; then
		die "экстенты $ROOTIMG изменились с момента установки дуалбута — нажми «Обновить дуалбут»"
	fi
}

queue_list() {
	for f in "$Q"/*; do
		[ -f "$f" ] && echo "queue=$(stat -c %s "$f") ${f##*/}"
	done
	true
}

do_sync() {
	check_map
	set --
	for f in "$Q"/*; do [ -f "$f" ] && set -- "$@" "$f"; done
	out=$("$BOX" "$MAP" "$DEV" put "$@" 2>&1); rc=$?
	echo "$out"
	[ $rc -eq 0 ] || die "$(echo "$out" | sed -n 's/^error=//p' | tail -1)"
	log "в ящике iOS: $# файл(ов), установятся при следующем запуске iOS"
}

status() {
	queue_list
	[ -f "$DATA/ipa-last.txt" ] && sed 's/^/last=/' "$DATA/ipa-last.txt"
	check_map >/dev/null
	"$BOX" "$MAP" "$DEV" status 2>&1
	true
}

add() {
	[ -f "$1" ] || die "нет файла $1"
	n=$(safe_name "$1") || die "плохое имя файла"
	[ "$(head -c 2 "$1")" = "PK" ] || die "$n — не .ipa (не zip)"
	cp "$1" "$Q/$n.tmp" && mv "$Q/$n.tmp" "$Q/$n" || die "не скопировал $n"
	log "добавлен $n"
	do_sync
}

del() {
	n=$(safe_name "$1") || die "плохое имя"
	rm -f "$Q/$n"
	log "убран из очереди $n"
	do_sync
}

downloads() {
	for d in /sdcard/Download /sdcard /sdcard/Documents; do
		for f in "$d"/*.ipa "$d"/*.IPA; do
			[ -f "$f" ] && echo "dl=$(stat -c %s "$f") $f"
		done
	done
	true
}

after_ios() {
	check_map >/dev/null
	st=$("$BOX" "$MAP" "$DEV" status 2>/dev/null) || return 0
	state=$(echo "$st" | sed -n 's/^state=//p')
	seq=$(echo "$st" | sed -n 's/^seq=//p')
	rseq=$(echo "$st" | sed -n 's/^result_seq=//p')
	if [ "$state" = 2 ] && [ "$seq" = "$rseq" ]; then
		{ date '+%F %T'; echo "$st" | sed -n 's/^result=//p'; } > "$DATA/ipa-last.txt"
		rm -f "$Q"/*
		log "iOS установил очередь: $(echo "$st" | grep -c '^result=OK') ок, $(echo "$st" | grep -c '^result=ERR') ошибок"
	fi
}

case "$1" in
	status) status ;;
	add) add "$2" ;;
	del) del "$2" ;;
	clear) rm -f "$Q"/*; log "очередь очищена"; do_sync ;;
	downloads) downloads ;;
	sync) do_sync ;;
	after_ios) after_ios ;;
	up_begin) n=$(safe_name "$2") || die "плохое имя"; rm -f "$UP"/*; : > "$UP/$n" ;;
	up_chunk) n=$(safe_name "$2") || die "плохое имя"; [ -f "$UP/$n" ] || die "загрузка не начата"
		printf '%s' "$3" | base64 -d >> "$UP/$n" || die "base64" ;;
	up_end) n=$(safe_name "$2") || die "плохое имя"; [ -f "$UP/$n" ] || die "нет загрузки"
		add "$UP/$n"; rc=$?; rm -f "$UP/$n"; exit $rc ;;
	*) echo "usage: ipa.sh status|add FILE|del NAME|clear|downloads|sync|after_ios"; exit 2 ;;
esac
