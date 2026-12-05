#!/system/bin/sh
# iOS Switch v4.1 (Nothing Phone 3a / volcano): universal dual boot from the phone.
# ONLY FOR KERNELSU / SukiSU.
#
#   common.sh status | install | upgrade | ios | restore | fastboot | mkpcboot | remove | migrate | log
#
# How it works:
#   On install, mkdualboot reads the user's current boot_<slot> (after a verified
#   backup), extracts/decompresses its Android kernel Image, patches the user's
#   real /data/volcano/iosroot.img UFS extents into payload-rel.bin's ADT,
#   combines shim.Image + Android Image + payload + original AVB vbmeta/footer,
#   and flashes it to boot_<slot>.
#   Normal boot -> Android; WebUI/Action ("ios") writes mark to ramoops and does
#   a warm reboot -> shim boots iOS. Holding power ~15 s (cold reset) -> Android.

MODDIR=${0%/*}
[ -f "$MODDIR/module.prop" ] || MODDIR=/data/adb/modules/ios_switch
DATA=/data/adb/ios_switch
SHIM=$MODDIR/shim.Image
PAYLOAD=$MODDIR/payload-rel.bin
ROOTIMG=/data/volcano/iosroot.img
PIN=$MODDIR/bin/pinfile
MKDUAL=$MODDIR/bin/mkdualboot
BACKUP=$DATA/boot_${CUR:-x}.stock.img
REQ='IOS:BOOT:REQ:V1!'
# v1/v2.0 leftovers
OLD_SHA=3c5873d3adda6a20b830031cb5d8c67d09ff0fac35291a69ef61e41fc31cf07f
OLD_SIZE=17747968
mkdir -p "$DATA"

log() { echo "$(date '+%F %T') $*" >> "$DATA/switch.log"; echo "$*"; }
die() { log "ОШИБКА: $*"; exit 1; }

CUR=$(getprop ro.boot.slot_suffix); CUR=${CUR#_}
case "$CUR" in a) OTHER=b ;; b) OTHER=a ;; *) die "неизвестный слот '$CUR'" ;; esac
BOOT=$(readlink -f /dev/block/by-name/boot_$CUR)
BACKUP=$DATA/boot_$CUR.stock.img
STOCK_SHA_FILE=$DATA/stock-boot.sha256
DUAL_SHA_FILE=$DATA/dual-boot.sha256
INST_MAP=$DATA/iosroot.map.installed
INST_VER=$DATA/installed.ver
REC=$(readlink -f /dev/block/by-name/recovery_$CUR)
RBACKUP=$DATA/recovery_$CUR.stock.img

chmod 0755 "$MKDUAL" "$PIN" 2>/dev/null

sha_head() { head -c "$2" "$1" | sha256sum | cut -d' ' -f1; }
sha_file() { sha256sum < "$1" | cut -d' ' -f1; }
ios_in() { [ -b "$1" ] && [ "$(sha_head "$1" "$OLD_SIZE")" = "$OLD_SHA" ]; }

is_dual_boot() {
	[ -x "$MKDUAL" ] || return 2
	"$MKDUAL" is-dual "$1" >/dev/null 2>&1
}

mod_ver() {
	grep '^version=' "$MODDIR/module.prop" 2>/dev/null | cut -d= -f2
}

write_verified() { # src dst
	n=$(stat -c %s "$1")
	blockdev --setrw "$2" 2>/dev/null
	dd if="$1" of="$2" bs=1048576 conv=fsync 2>/dev/null || return 1
	sync
	echo 3 > /proc/sys/vm/drop_caches
	[ "$(sha_head "$2" "$n")" = "$(sha_file "$1")" ]
}

v1_leftover() {
	[ -f "$DATA/boot_$OTHER.android.img" ] && ios_in "$(readlink -f /dev/block/by-name/boot_$OTHER)"
}

needs_rebuild() {
	[ -f "$DUAL_SHA_FILE" ] || return 0
	[ "$(sha_file "$BOOT")" = "$(cat "$DUAL_SHA_FILE" 2>/dev/null)" ] || return 0
	[ -f "$INST_VER" ] && [ "$(cat "$INST_VER" 2>/dev/null)" = "$(mod_ver)" ] || return 0
	[ -f "$ROOTIMG" ] || return 0
	[ -f "$INST_MAP" ] || return 0
	"$PIN" map "$ROOTIMG" > "$DATA/iosroot.map.chk" 2>/dev/null || return 0
	if ! cmp -s "$DATA/iosroot.map.chk" "$INST_MAP"; then
		rm -f "$DATA/iosroot.map.chk"
		return 0
	fi
	rm -f "$DATA/iosroot.map.chk"
	return 1
}

status() {
	echo "slot=$CUR"
	if [ -f "$ROOTIMG" ]; then echo "iosroot=1"; else echo "iosroot=0"; fi
	is_dual_boot "$BOOT"
	rc=$?
	if [ "$rc" -eq 0 ]; then
		if needs_rebuild; then
			echo "dual=0"
			echo "dual_old=1"
		else
			echo "dual=1"
			echo "dual_old=0"
		fi
		echo "boot_stock=0"
	elif [ "$rc" -eq 1 ]; then
		echo "dual=0"
		echo "dual_old=0"
		echo "boot_stock=1"
	else
		echo "dual=0"
		echo "dual_old=0"
		echo "boot_stock=0"
	fi
	if [ -f "$BACKUP" ]; then echo "backup=1"; else echo "backup=0"; fi
	if ios_in "$REC"; then echo "recovery_ios=1"; else echo "recovery_ios=0"; fi
	if v1_leftover; then echo "v1_leftover=1"; else echo "v1_leftover=0"; fi
	echo "img=$(mod_ver)"
	[ -f "$DATA/last_ios" ] && echo "last_ios=$(cat "$DATA/last_ios")"
	true
}

install() {
	[ -f "$SHIM" ] || die "нет $SHIM"
	[ -f "$PAYLOAD" ] || die "нет $PAYLOAD"
	[ -x "$MKDUAL" ] || die "нет $MKDUAL"
	[ -x "$PIN" ] || die "нет $PIN"
	[ -f "$ROOTIMG" ] || die "нет $ROOTIMG — сначала разверни образ корня iOS (pinfile + extwrite)"

	"$PIN" map "$ROOTIMG" > "$DATA/iosroot.map.new" 2>"$DATA/pin.err" || die "pinfile map не сработал: $(cat "$DATA/pin.err")"

	is_dual_boot "$BOOT"
	rc=$?
	if [ "$rc" -eq 0 ]; then
		[ -f "$BACKUP" ] || die "в boot_$CUR уже дуалбут, а бэкапа $BACKUP нет — не трогаю"
		is_dual_boot "$BACKUP"
		brc=$?
		[ "$brc" -eq 1 ] || die "бэкап $BACKUP повреждён или сам содержит дуалбут"
		if [ -f "$STOCK_SHA_FILE" ]; then
			[ "$(sha_file "$BACKUP")" = "$(cat "$STOCK_SHA_FILE")" ] || die "бэкап $BACKUP повреждён (sha256)"
		fi
		if ! needs_rebuild; then
			log "актуальный дуалбут уже стоит в boot_$CUR"
			rm -f "$DATA/iosroot.map.new"
			return 0
		fi
		log "обновляю дуалбут в boot_$CUR под текущий модуль и экстенты ..."
	elif [ "$rc" -eq 1 ]; then
		log "бэкап boot_$CUR -> $BACKUP"
		cur=$(sha_file "$BOOT")
		dd if="$BOOT" of="$BACKUP.tmp" bs=1048576 2>/dev/null || die "не смог прочитать boot_$CUR"
		[ "$(sha_file "$BACKUP.tmp")" = "$cur" ] || { rm -f "$BACKUP.tmp"; die "бэкап не совпал с разделом"; }
		mv "$BACKUP.tmp" "$BACKUP"
		echo "$cur" > "$STOCK_SHA_FILE"
	else
		rm -f "$DATA/iosroot.map.new"
		die "boot_$CUR не похож на корректный Android boot образ"
	fi

	log "собираю dual-boot образ из boot_$CUR и экстентов iosroot.img ..."
	if ! "$MKDUAL" build "$BACKUP" "$SHIM" "$PAYLOAD" "$DATA/iosroot.map.new" "$DATA/dual-boot.tmp" >> "$DATA/switch.log" 2>&1; then
		rm -f "$DATA/dual-boot.tmp" "$DATA/iosroot.map.new"
		die "сборка dual-boot образа не удалась (подробности в $DATA/switch.log)"
	fi

	n=$(stat -c %s "$DATA/dual-boot.tmp")
	psize=$(blockdev --getsize64 "$BOOT")
	[ "$n" -le "$psize" ] || { rm -f "$DATA/dual-boot.tmp" "$DATA/iosroot.map.new"; die "образ $n байт больше раздела boot_$CUR ($psize)"; }

	log "пишу дуалбут в boot_$CUR"
	if ! write_verified "$DATA/dual-boot.tmp" "$BOOT"; then
		log "проверка не прошла, возвращаю сохранённый boot_$CUR"
		write_verified "$BACKUP" "$BOOT" || die "ВОЗВРАТ НЕ ПРОШЁЛ: прошей с ПК fastboot flash boot_$CUR $BACKUP"
		rm -f "$DATA/dual-boot.tmp" "$DATA/iosroot.map.new"
		die "дуалбут не записан, boot_$CUR восстановлен"
	fi

	sha_file "$DATA/dual-boot.tmp" > "$DUAL_SHA_FILE"
	mv "$DATA/iosroot.map.new" "$INST_MAP"
	mod_ver > "$INST_VER"
	rm -f "$DATA/dual-boot.tmp"
	log "готово: дуалбут в boot_$CUR. Обычная загрузка = Android, «Действие» = iOS"
}

upgrade() {
	install
}

restore() {
	[ -f "$BACKUP" ] || die "нет бэкапа $BACKUP"
	is_dual_boot "$BACKUP"
	[ "$?" -eq 1 ] || die "бэкап $BACKUP повреждён или содержит дуалбут"
	if [ -f "$STOCK_SHA_FILE" ]; then
		[ "$(sha_file "$BACKUP")" = "$(cat "$STOCK_SHA_FILE")" ] || die "бэкап $BACKUP повреждён"
	fi
	is_dual_boot "$BOOT"
	if [ "$?" -eq 1 ]; then
		log "boot_$CUR уже не дуалбут"
		return 0
	fi
	log "возвращаю сохранённый boot_$CUR"
	write_verified "$BACKUP" "$BOOT" || die "запись не прошла проверку: fastboot flash boot_$CUR $BACKUP с ПК"
	rm -f "$DUAL_SHA_FILE" "$INST_MAP" "$INST_VER"
	log "boot_$CUR восстановлен из бэкапа"
}

mkpcboot() {
	out=${1:-/data/local/tmp/shim-boot-ios.img}
	[ -f "$ROOTIMG" ] || die "нет $ROOTIMG"
	"$PIN" map "$ROOTIMG" > "$DATA/iosroot.map.new" 2>/dev/null || die "pinfile map не сработал"
	"$MKDUAL" bootimg "$SHIM" "$PAYLOAD" "$DATA/iosroot.map.new" "$out" || die "ошибка сборки $out"
	rm -f "$DATA/iosroot.map.new"
	log "собран образ для fastboot boot: $out"
}

mark_req() {
	err=""
	if [ -c /dev/pmsg0 ]; then
		e=$( { printf '%s' "$REQ" > /dev/pmsg0; } 2>&1 ) && { MARK_VIA=pmsg; return 0; }
		err="pmsg: $e"
		for k in /data/adb/ksud /data/adb/ksu/bin/ksud; do
			[ -x "$k" ] && "$k" sepolicy patch "allow * pmsg_device chr_file { open write append getattr }" >/dev/null 2>&1
		done
		e=$( { printf '%s' "$REQ" > /dev/pmsg0; } 2>&1 ) && { MARK_VIA=pmsg2; return 0; }
		e=$( { echo -n "$REQ" | dd of=/dev/pmsg0 bs=16 count=1; } 2>&1 ) && { MARK_VIA=pmsg-dd; return 0; }
		err="$err; dd: $e"
	else
		err="нет /dev/pmsg0"
	fi
	if [ -d /sys/fs/pstore ] || grep -q ramoops /proc/iomem 2>/dev/null; then
		e=$( { printf '<6>sweet: %s\n' "$REQ" > /dev/kmsg; } 2>&1 ) && { MARK_VIA=kmsg; return 0; }
		err="$err; kmsg: $e"
	fi
	MARK_ERR=$err
	return 1
}

to_ios() {
	is_dual_boot "$BOOT" || die "дуалбут не установлен (кнопка «Установить дуалбут»), или запускай с ПК через fastboot"
	if needs_rebuild; then
		die "экстенты iosroot.img или версия модуля изменились — сначала нажми «Обновить дуалбут»"
	fi
	echo warm > /sys/kernel/reboot/mode 2>/dev/null
	[ "$(cat /sys/kernel/reboot/mode 2>/dev/null)" = warm ] || die "не удалось включить тёплую перезагрузку"
	mark_req || die "не записал метку ($MARK_ERR; контекст $(cat /proc/self/attr/current 2>/dev/null))"
	log "метка записана через $MARK_VIA"
	touch "$DATA/booting"
	log "перезагрузка в iOS (выход: держать питание ~15 с)"
	sync
	sleep 1
	reboot
}

to_fastboot() {
	touch "$DATA/booting"
	log "перезагрузка в fastboot (дальше на ПК: fastboot boot shim-boot-ios.img)"
	sync
	svc power reboot bootloader 2>/dev/null || reboot bootloader
}

remove() {
	ios_in "$REC" || return 0
	[ -f "$RBACKUP" ] || die "в recovery_$CUR iOS, а бэкапа нет — прошей стоковый recovery с ПК"
	log "возвращаю стоковый recovery_$CUR"
	write_verified "$RBACKUP" "$REC" || die "запись recovery_$CUR не прошла проверку"
}

migrate() {
	v1_leftover || return 0
	b=$DATA/boot_$OTHER.android.img
	head -c 8 "$b" | grep -q 'ANDROID!' || die "бэкап v1 $b не похож на boot-образ"
	log "v1: возвращаю Android boot в boot_$OTHER"
	write_verified "$b" "$(readlink -f /dev/block/by-name/boot_$OTHER)" || die "запись boot_$OTHER не прошла проверку"
	mv "$b" "$b.restored"
}

case "$1" in
	status) status ;;
	install) install ;;
	upgrade) upgrade ;;
	ios) to_ios ;;
	restore) restore ;;
	fastboot) to_fastboot ;;
	mkpcboot) mkpcboot "$2" ;;
	remove) remove ;;
	migrate) migrate ;;
	log) tail -n 40 "$DATA/switch.log" 2>/dev/null ;;
	*) echo "usage: common.sh status|install|upgrade|ios|restore|fastboot|mkpcboot|remove|migrate|log" ;;
esac
