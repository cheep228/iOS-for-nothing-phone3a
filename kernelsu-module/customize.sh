#!/system/bin/sh
# SukiSU / KernelSU installer ONLY (does NOT work on Magisk).
# Flashes nothing at install time: the dual-boot image is built and flashed
# from the WebUI ("Установить дуалбут") using the user's own boot_<slot>
# and /data/volcano/iosroot.img extents after a verified backup.
SKIPUNZIP=0
ui_print "- iOS Switch v3.7 (ТОЛЬКО ДЛЯ KERNELSU / SukiSU)"
if [ "${KSU:-}" != "true" ] && [ ! -d /data/adb/ksu ] && [ ! -x /data/adb/ksud ]; then
	abort "! Этот модуль работает ТОЛЬКО в KernelSU / SukiSU (Magisk не поддерживается)!"
fi
case "$(getprop ro.boot.slot_suffix)" in _a|_b) ;; *) abort "! Неизвестный слот загрузки" ;; esac
set_perm_recursive "$MODPATH" 0 0 0755 0644
for f in common.sh ipa.sh action.sh service.sh uninstall.sh bin/ipabox bin/pinfile bin/extwrite bin/mkdualboot; do
	[ -f "$MODPATH/$f" ] && set_perm "$MODPATH/$f" 0 0 0755
done
sh "$MODPATH/common.sh" remove | while read -r l; do ui_print "  $l"; done
sh "$MODPATH/common.sh" migrate | while read -r l; do ui_print "  $l"; done
ui_print "- Требуется /data/volcano/iosroot.img (записанный через pinfile + extwrite)."
ui_print "- После перезагрузки открой WebUI модуля -> «Установить дуалбут»."
ui_print "- Кнопка «Действие» = перезагрузка в iOS, выход: держать питание ~15 с."
ui_print "- Удаление модуля автоматически вернёт сохранённый boot."
